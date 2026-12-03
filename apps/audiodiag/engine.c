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

#define EX ((struct eng_ex *)ENG_NC_PA)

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

/* both engines' memory, in the private WB region: the table itself at ENG_DATA_OFF (no global in the image: this
 * core must never write there) */
struct engines {
	nam_a2full_weights_t *fw;
	nam_a2full_state_t *fs;
	nam_a2full_t *fi;
	nam_a2lite_weights_t *lw;
	nam_a2lite_state_t *ls;
	nam_a2lite_t *li;
};
#define E ((struct engines *)(ENG_WB_PA + ENG_DATA_OFF))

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
