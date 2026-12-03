/*
 * The passthru engine core (see engine.h). Built with FP/NEON (FPCFLAGS). Everything this core writes while its MMU
 * is on is at ENG_WB_PA (private, write-back) or ENG_NC_PA (shared, non-cacheable): nothing in the image, whose
 * memory the MMU-off cores use uncached. No kprintf here.
 */
#include <stdint.h>
#include <string.h>
#include "engine.h"
#include "../../platform/mmu.h"
#include "nam_a2full.h"
#include "nam_a2lite.h"
#include "namb_reader.h"
#include "a2dp.h"
#include "oi_codec_sbc.h"

#define EX ((struct eng_ex *)ENG_NC_PA)
#define A2 ((struct a2dp_ex *)(ENG_NC_PA + A2DP_OFF))

/*
 * mmu_run_on(fn, arg, sp, ttbr): switch to the stack sp (in the WB region, still with the MMU off), turn this
 * core's MMU and caches on with ttbr (MAIR/TCR as boot/start.S), call fn(arg), read back the old stack pointer
 * while the MMU is still on, turn MMU and caches off, return fn's result on the old stack. The old (image) stack is
 * only written before the MMU goes on and read after it goes off.
 */
int mmu_run_on(int (*fn)(void *), void *arg, uint64_t sp, uint64_t ttbr);
__asm__(
	".text\n"
	".globl mmu_run_on\n"
	".type mmu_run_on, %function\n"
	"mmu_run_on:\n"
	"	stp	x29, x30, [sp, #-16]!\n"
	"	mov	x9, sp\n"
	"	mov	sp, x2\n"
	"	str	x9, [sp, #-16]!\n"
	"	dsb	sy\n"
	"	ldr	x10, =0x44ff00\n"
	"	msr	mair_el1, x10\n"
	"	ldr	x10, =0x20080351c\n"
	"	msr	tcr_el1, x10\n"
	"	msr	ttbr0_el1, x3\n"
	"	isb\n"
	"	tlbi	vmalle1\n"
	"	dsb	nsh\n"
	"	ic	iallu\n"
	"	dsb	nsh\n"
	"	isb\n"
	"	mrs	x10, sctlr_el1\n"
	"	mov	x11, #((1 << 0) | (1 << 2) | (1 << 12))\n"
	"	orr	x10, x10, x11\n"
	"	msr	sctlr_el1, x10\n"
	"	isb\n"
	"	mov	x11, x0\n"
	"	mov	x0, x1\n"
	"	blr	x11\n"
	"	ldr	x9, [sp]\n"
	"	mrs	x10, sctlr_el1\n"
	"	mov	x11, #((1 << 0) | (1 << 2) | (1 << 12))\n"
	"	bic	x10, x10, x11\n"
	"	msr	sctlr_el1, x10\n"
	"	isb\n"
	"	mov	sp, x9\n"
	"	ldp	x29, x30, [sp], #16\n"
	"	ret\n"
	".ltorg\n"
	".size mmu_run_on, . - mmu_run_on\n");

static inline uint64_t cntvct(void)
{
	uint64_t v;
	__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
	return v;
}

static inline void dmb(void) { __asm__ volatile("dmb sy" ::: "memory"); }

static void *wb_alloc(uint64_t *at, uint64_t size)
{
	uint64_t a = (*at + 63) & ~63ull;
	*at = a + size;
	return (void *)a;
}

/* ---- the backing track: SBC decoding (Android's decoder; integer only), state in the private WB region ---- */
struct sbc_dec {
	OI_CODEC_SBC_DECODER_CONTEXT ctx;
	uint32_t data[CODEC_DATA_WORDS(2, SBC_CODEC_FAST_FILTER_BUFFERS)];
	uint32_t epoch;
	int ok;
	uint8_t buf[A2DP_SLOT];
	int16_t pcm[2 * SBC_MAX_SAMPLES_PER_FRAME];
};

/* ---- the backing track resampled to 48 kHz for cpu0 (Catmull-Rom, clock servo holding TRK_TARGET_MS) ---- */
#define TRK_TARGET_MS	150		/* jitter buffer kept in the PCM ring */
#define TRK_PPM_MAX	1000		/* servo range (1000 ppm = 1.7 cents) */
#define TRK_FADE	480		/* 10 ms fade-in after a (re)start */
struct trk {
	int playing;
	uint32_t idx;			/* input frame of w[1]: the output lies between w[1] and w[2] */
	uint32_t frac;			/* Q32 */
	int32_t w[4][2];
	int32_t lvl_q8;			/* smoothed input level, frames Q8 */
	uint32_t rate, step_nom, step, fade, n_since;
};

/* both engines' memory, in the private WB region: the table itself at ENG_DATA_OFF (no global in the image: this
 * core must never write there) */
struct engines {
	nam_a2full_weights_t *fw;
	nam_a2full_state_t *fs;
	nam_a2full_t *fi;
	nam_a2lite_weights_t *lw;
	nam_a2lite_state_t *ls;
	nam_a2lite_t *li;
	struct sbc_dec *sd;
	struct trk *tk;
};
#define E ((struct engines *)(ENG_WB_PA + ENG_DATA_OFF))

/* Decode one waiting media packet into the PCM ring (dropped whole when cpu0 has no room for it). */
static void sbc_step(void)
{
	struct a2dp_ex *a = A2;
	struct sbc_dec *sd = E->sd;
	uint32_t tail = a->pkt_tail;
	if (a->pkt_head == tail)
		return;
	dmb();
	uint64_t t0 = cntvct();
	if (!sd->ok || sd->epoch != a->epoch) {
		sd->epoch = a->epoch;
		sd->ok = OI_CODEC_SBC_DecoderReset(&sd->ctx, sd->data, sizeof(sd->data), 2, 2, 0) == OI_OK;
	}
	uint32_t len = a->len[tail % A2DP_SLOTS];
	if (len > A2DP_SLOT)
		len = 0;
	memcpy(sd->buf, (const void *)a->pkt[tail % A2DP_SLOTS], len);
	const OI_BYTE *p = sd->buf;
	uint32_t left = len;
	uint32_t head = a->pcm_head;
	while (sd->ok && left > 0) {
		uint32_t bytes = sizeof(sd->pcm);
		OI_STATUS s = OI_CODEC_SBC_DecodeFrame(&sd->ctx, &p, &left, sd->pcm, &bytes);
		if (s != OI_OK) {
			a->dec_errors++;
			break;				/* the rest of this packet is skipped */
		}
		unsigned ch = sd->ctx.common.frameInfo.nrof_channels;
		uint32_t n = bytes / (2u * 2u);		/* stereo stride: mono fills the even samples only */
		if (ch == 1)
			for (uint32_t i = 0; i < n; i++)
				sd->pcm[2 * i + 1] = sd->pcm[2 * i];
		if (head - a->pcm_tail + n > A2DP_PCM) {
			a->pcm_overrun++;
			continue;
		}
		for (uint32_t i = 0; i < n; i++) {
			uint32_t k = (head + i) & (A2DP_PCM - 1);
			a->pcm[2 * k] = sd->pcm[2 * i];
			a->pcm[2 * k + 1] = sd->pcm[2 * i + 1];
		}
		head += n;
		a->dec_frames++;
		a->dec_rate = sd->ctx.common.frameInfo.frequency;
		a->dec_channels = ch;
	}
	dmb();
	a->pcm_head = head;
	a->pkt_tail = tail + 1;
	uint32_t dt = (uint32_t)(cntvct() - t0);
	if (dt > a->dec_max_ticks)
		a->dec_max_ticks = dt;
}

/* Load the staged capture (ENG_NC_PA + ENG_STAGE_OFF) into the engine of its architecture, prewarm it and make it
 * the running one. On any error the previous capture keeps running. */
static void load_staged(struct eng_ex *ex)
{
	uint64_t t0 = cntvct();
	const uint8_t *nb = (const uint8_t *)(ENG_NC_PA + ENG_STAGE_OFF);
	uint32_t len = ex->load_len;
	namb_model_t m;
	namb_status_t s = len > ENG_STAGE_MAX ? NAMB_ERR_SIZE : namb_parse(nb, len, &m);
	if (s == NAMB_OK)
		s = namb_verify_crc(nb, len);
	uint32_t kind = ENG_NONE;
	if (s == NAMB_OK)
		kind = namb_check_a2full(&m) == NAMB_OK ? ENG_A2FULL : namb_check_a2lite(&m) == NAMB_OK ? ENG_A2LITE : ENG_NONE;
	if (s == NAMB_OK && kind == ENG_NONE)
		s = NAMB_ERR_SHAPE;
	ex->namb_status = (uint32_t)s;
	if (s != NAMB_OK)
		return;
	if (kind == ENG_A2FULL) {
		if (nam_a2full_load_weights(E->fw, m.weights, (int)m.weight_count)) {
			ex->namb_status = 101;
			return;
		}
		nam_a2full_init(E->fi, E->fw, E->fs);
		nam_a2full_prewarm(E->fi);
	} else {
		if (nam_a2lite_load_weights(E->lw, m.weights, (int)m.weight_count)) {
			ex->namb_status = 102;
			return;
		}
		nam_a2lite_init(E->li, E->lw, E->ls);
		nam_a2lite_prewarm(E->li);
	}
	ex->weight_count = (uint32_t)m.weight_count;
	ex->kind = kind;
	ex->loads++;
	ex->load_ticks = (uint32_t)(cntvct() - t0);
	ex->prewarm_ticks = ex->load_ticks;
}

static void trk_load(struct a2dp_ex *a, struct trk *k, unsigned i, uint32_t frame)
{
	uint32_t v = ((volatile uint32_t *)a->pcm)[frame & (A2DP_PCM - 1)];
	k->w[i][0] = (int16_t)(v & 0xffff);
	k->w[i][1] = (int16_t)(v >> 16);
}

static void trk_restart(struct a2dp_ex *a, struct trk *k, uint32_t head, uint32_t target)
{
	k->idx = head - target, k->frac = 0;
	for (unsigned i = 0; i < 4; i++)
		trk_load(a, k, i, k->idx - 1 + i);
	k->lvl_q8 = (int32_t)(target << 8);
	a->pcm_tail = k->idx - 1;
}

/* servo: once per 120 output frames */
static void trk_servo(struct a2dp_ex *a, struct trk *k, uint32_t head, uint32_t target)
{
	uint32_t lvl = head - k->idx;
	if (lvl > target + k->rate * 4 / 10) {		/* far too much buffered (a burst after a stall): jump */
		a->trk_resyncs++;
		trk_restart(a, k, head, target);
		lvl = target;
	}
	k->lvl_q8 += (((int32_t)lvl << 8) - k->lvl_q8) >> 7;
	int32_t err = (k->lvl_q8 >> 8) - (int32_t)target;
	int32_t ppm = (int32_t)((int64_t)err * 10000 / (int32_t)k->rate);	/* 100 ms off -> 1000 ppm */
	ppm = ppm > TRK_PPM_MAX ? TRK_PPM_MAX : ppm < -TRK_PPM_MAX ? -TRK_PPM_MAX : ppm;
	a->trk_ppm = ppm;
	if (a->trk_frames > 48000u * 5) {
		if (ppm < a->trk_ppm_min)
			a->trk_ppm_min = ppm;
		if (ppm > a->trk_ppm_max)
			a->trk_ppm_max = ppm;
	}
	k->step = (uint32_t)((int64_t)k->step_nom + (int64_t)k->step_nom * ppm / 1000000);
}

/* keep A2DP_AHEAD frames of the 48 kHz track ready for cpu0 (at most 240 per call) */
static void trk_step(void)
{
	struct a2dp_ex *a = A2;
	struct trk *k = E->tk;
	uint32_t oh = a->out_head;
	uint32_t room = A2DP_AHEAD - (oh - a->out_tail);
	if ((int32_t)room <= 0)
		return;
	if (room > 240)
		room = 240;
	uint32_t head = a->pcm_head;
	dmb();
	uint32_t rate = a->dec_rate ? a->dec_rate : 44100;
	if (rate != k->rate) {
		k->rate = rate;
		k->step_nom = (uint32_t)(((uint64_t)rate << 32) / 48000u);
		k->step = k->step_nom;
	}
	uint32_t target = rate * TRK_TARGET_MS / 1000;
	if (!k->playing) {
		if (head - a->pcm_tail < target || head - a->pcm_tail > A2DP_PCM)
			return;			/* nothing to play: cpu0 fades its last sample out */
		k->playing = 1, k->fade = 0, k->n_since = 0;
		a->trk_starts++;
		trk_restart(a, k, head, target);
		k->step = k->step_nom;
	}
	for (uint32_t f = 0; f < room && k->playing; f++) {
		if (k->n_since++ >= 120) {
			k->n_since = 0;
			trk_servo(a, k, head, target);
		}
		int64_t t = k->frac >> 16;		/* Q16 */
		int32_t y[2];
		for (unsigned c = 0; c < 2; c++) {
			int64_t p0 = k->w[0][c], p1 = k->w[1][c], p2 = k->w[2][c], p3 = k->w[3][c];
			int64_t A = -p0 + 3 * p1 - 3 * p2 + p3, B = 2 * p0 - 5 * p1 + 4 * p2 - p3, C = p2 - p0;
			int64_t v = p1 + ((((((A * t) >> 16) + B) * t >> 16) + C) * t >> 17);
			y[c] = (int32_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
		}
		if (k->fade < TRK_FADE) {
			y[0] = y[0] * (int32_t)k->fade / TRK_FADE, y[1] = y[1] * (int32_t)k->fade / TRK_FADE;
			k->fade++;
		}
		a->out[oh & (A2DP_OUT - 1)] = (uint32_t)(uint16_t)y[0] | (uint32_t)(uint16_t)y[1] << 16;
		oh++;
		a->trk_frames++;
		uint64_t pos = (uint64_t)k->frac + k->step;
		k->frac = (uint32_t)pos;
		for (uint32_t n = (uint32_t)(pos >> 32); n; n--) {
			if ((int32_t)(head - (k->idx + 3)) <= 0) {	/* ran dry: stop, wait for a refill */
				k->playing = 0;
				if (a->state == BTS_STREAMING)
					a->trk_underruns++;
				break;
			}
			for (unsigned i = 0; i < 3; i++)
				k->w[i][0] = k->w[i + 1][0], k->w[i][1] = k->w[i + 1][1];
			trk_load(a, k, 3, k->idx + 3);
			k->idx++;
		}
	}
	a->pcm_tail = k->idx - 1;
	dmb();
	a->out_head = oh;
}

static int engine_main(void *unused)
{
	(void)unused;
	struct eng_ex *ex = EX;
	ex->state = ENG_LOADING;
	uint64_t at = ENG_WB_PA + ENG_DATA_OFF + sizeof(struct engines);
	E->fw = wb_alloc(&at, sizeof(*E->fw));
	E->fs = wb_alloc(&at, sizeof(*E->fs));
	E->fi = wb_alloc(&at, sizeof(*E->fi));
	E->lw = wb_alloc(&at, sizeof(*E->lw));
	E->ls = wb_alloc(&at, sizeof(*E->ls));
	E->li = wb_alloc(&at, sizeof(*E->li));
	E->sd = wb_alloc(&at, sizeof(*E->sd));
	E->sd->ok = 0;
	E->tk = wb_alloc(&at, sizeof(*E->tk));
	memset(E->tk, 0, sizeof(*E->tk));
	ex->kind = ENG_NONE;
	uint32_t done = ex->load_done;
	if (ex->load_req != done) {			/* the first capture */
		load_staged(ex);
		dmb();
		ex->load_done = done = ex->load_req;
	}
	if (ex->kind == ENG_NONE) {
		ex->err = 1;
		ex->state = ENG_FAILED;
		return 1;
	}
	dmb();
	ex->state = ENG_READY;

	float in[ENG_BLOCK], out[ENG_BLOCK];
	const float *ip[1] = { in };
	float *op[1] = { out };
	uint32_t in_tail = ex->in_tail, out_head = ex->out_head;
	while (!ex->stop) {
		uint32_t req = ex->load_req;
		if (req != done) {			/* a capture switch: the input meanwhile is dropped (overrun) */
			dmb();
			load_staged(ex);
			dmb();
			ex->load_done = done = req;
			in_tail = ex->in_head;		/* skip the input that piled up meanwhile: no late burst */
		}
		sbc_step();				/* the backing track, one packet (~7 SBC frames) at most */
		trk_step();				/* and resampled for cpu0 */
		uint32_t in_head = ex->in_head;
		dmb();
		if (in_head - in_tail < ENG_BLOCK)
			continue;
		if (in_head - in_tail > ENG_RING) {		/* fell behind: drop to the newest block */
			ex->in_overrun++;
			in_tail = in_head - ENG_BLOCK;
		}
		float ig = (float)ex->in_gain_q16 * (1.0f / (65536.0f * 32768.0f));
		float og = (float)ex->out_gain_q16 * (32768.0f / 65536.0f);
		for (int i = 0; i < ENG_BLOCK; i++)
			in[i] = (float)ex->in[(in_tail + (uint32_t)i) & (ENG_RING - 1)] * ig;
		uint64_t tb = cntvct();
		if (ex->kind == ENG_A2LITE)
			nam_a2lite_process(E->li, ip, op, ENG_BLOCK);
		else
			nam_a2full_process(E->fi, ip, op, ENG_BLOCK);
		uint32_t dt = (uint32_t)(cntvct() - tb);
		uint32_t clipped = 0;
		for (int i = 0; i < ENG_BLOCK; i++) {
			float y = out[i] * og;
			int32_t v = (int32_t)(y >= 0 ? y + 0.5f : y - 0.5f);
			if (v > 32767)
				v = 32767, clipped++;
			else if (v < -32767)
				v = -32767, clipped++;
			ex->out[(out_head + (uint32_t)i) & (ENG_RING - 1)] = (int16_t)v;
		}
		in_tail += ENG_BLOCK;
		out_head += ENG_BLOCK;
		dmb();
		ex->in_tail = in_tail;
		ex->out_head = out_head;
		ex->blocks++;
		ex->clipped += clipped;
		ex->blk_last_ticks = dt;
		ex->blk_sum_ticks += dt;
		if (dt > ex->blk_max_ticks)
			ex->blk_max_ticks = dt;
	}
	ex->state = ENG_STOPPED;
	dmb();
	return 0;
}

int engine_job(void *ttbr)
{
	return mmu_run_on(engine_main, 0, ENG_WB_PA + ENG_STACK_SIZE, (uint64_t)(uintptr_t)ttbr);
}
