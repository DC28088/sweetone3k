/*
 * M5c passthrough (included by main.c in the `passthru` build): guitar -> AB13X (USB, phone is the host) -> the
 * TONE3000 A2-Full NAM engine on cpu6 (engine.c) -> FIFO -> ASM stream (low-latency mode, 2.5 ms periods) ->
 * CDC_DMA_RX_0 -> WCD9375 headphone output, with a soft limiter. The PC's USB log is gone while the phone is the
 * USB host: everything is kept in the RAM log and goes out once the PC is plugged back in.
 *
 * Clocks: the AB13X sends 48 samples per 1 ms frame from its own clock; the ADSP consumes periods at the codec
 * clock. Between them a FIFO; no resampling yet (no drift measured over 60 s). Short reads are padded (holding the
 * last sample) and an overfull FIFO is trimmed, both counted.
 */
#include <string.h>
#include "../../platform/xhci.h"
#include "../../platform/otg.h"
#include "../../platform/spmi.h"
#include "../../platform/mmu.h"
#include "engine.h"

#define PT_PARTS	1		/* parts[] below; A/B comparisons (runs 4-6) = more entries */
#define PT_PART_MS	120000
#define PT_MS		(PT_PARTS * PT_PART_MS)
#define PT_VBUS_MAX	(PT_MS + 25000)	/* VBUS time limit (enumeration + passthrough + teardowns) */
#define PT_DIGITAL_DB	0		/* WCD RX digital volume (run 2 at -10 dB: "faint") */
#define PT_ANALOG_VOL	24		/* WCD "HPHL/HPHR Volume", the top (vendor default 20); USER after run 6: louder */
#define PT_KNEE		16384		/* soft limiter: linear below -6 dBFS, approaching full scale above */
#define PT_SLACK	144		/* FIFO margin kept after each write (3 ms) against loop/DSP jitter */
/* at a write: more than period + slack + 2 ms waiting is trimmed to period + slack; the first writes fill every
 * queue slot at once, so the prefill is inflight x period + slack */
#define PT_SKIP_PKTS	200		/* first 200 ms of capture discarded (AB13X start-up transient) */
#define PT_FADE		9600		/* 200 ms fade-in of the output */
#define FIFO_N		16384u		/* power of two */
#define PT_SECS		(PT_MS / 1000 + 2 * PT_PARTS + 2)

void app_emergency(void) { otg_emergency(); }

static struct otg og;
static struct xhci_result xr;
static struct xhci_audio au;
static int16_t fifo[FIFO_N];
static uint32_t f_head, f_tail;		/* head: written, tail: read (free-running) */

static struct {
	uint32_t pkts, skipped, zero_len, cc_bad, overflow, samples_in;
	int started;
	uint64_t t_first_pkt, t_first_write, t_end;
} pt;

/* the parts: ASM/ADM performance mode, frames per WRITE, writes queued at the ADSP, through the NAM engine,
 * output gain (Q8, 256 = 1.0) before the soft limiter */
static const struct { const char *name; unsigned perf, frames, inflight, nam, gain_q8; } parts[PT_PARTS] = {
	/* the default since run 6: NAM through the A2-Full engine, low-latency mode, 2.5 ms periods (USER: 2.5 ms
	 * "felt tighter", NAM "sounded like an amp") */
	{ "NAM A2-FULL, 2.5 MS PERIODS", 1, 120, 2, 1, 1024 },	/* x4 into the limiter (run 6 at x2: never limited) */
};

/* ---- the engine core (cpu6) ---- */
#define ENG_CORE	6
#define EXC ((struct eng_ex *)ENG_NC_PA)
extern char _head[], _end[];
static int eng_rc = -99, route_engine;
static uint32_t eng_in_head, eng_out_tail;
static uint64_t eng_ttbr;
static unsigned cur_part, cur_frames;
static uint64_t part_t0;

static struct part_stats {
	uint32_t writes, pad, trim, clipped, sent, completed, status, failed, adm_default, done;
	uint32_t gap_min_us, gap_max_us, streamed_ms;
	uint32_t st_n, st_err, st_err_code, st_last_written_us;	/* session-time replies */
	int32_t lat_min_us, lat_max_us;
	int64_t lat_sum_us;
	uint64_t st_last_us;
	const char *why;
	int no_engine;
} ps[PT_PARTS];

static struct pt_sec {
	uint8_t part;
	uint16_t fifo_min, fifo_max, peak_in, done;
	uint16_t pkts, writes, pad, trim;
	uint16_t gap_max_ms;
	uint16_t bad, loop_max_ms;		/* capture events lost/bad; slowest main-loop pass */
	uint16_t out_peak;			/* after gain and limiter */
} sec[PT_SECS];
static unsigned nsec;

static uint32_t fifo_level(void) { return f_head - f_tail; }

static void cap_packet(const uint8_t *p, unsigned len, unsigned cc)
{
	if (!p || (cc != 1 && cc != 13)) {
		pt.cc_bad++;
		sec[nsec].bad++;
		if (!p)
			return;
	}
	if (!pt.pkts++)
		pt.t_first_pkt = ticks();
	if (!len)
		pt.zero_len++;
	if (pt.pkts <= PT_SKIP_PKTS) {
		pt.skipped++;
		return;
	}
	struct pt_sec *s = &sec[nsec];
	s->pkts++;
	for (unsigned i = 0; i + 1 < len; i += 2) {
		int16_t v = (int16_t)(p[i] | p[i + 1] << 8);
		uint16_t a = (uint16_t)(v < 0 ? -(int32_t)v : v);
		if (a > s->peak_in)
			s->peak_in = a;
		pt.samples_in++;
		if (route_engine) {
			EXC->in[eng_in_head++ & (ENG_RING - 1)] = v;
			continue;
		}
		if (fifo_level() >= FIFO_N) {
			pt.overflow++;
			continue;
		}
		fifo[f_head++ & (FIFO_N - 1)] = v;
	}
	if (route_engine) {
		dsb();
		EXC->in_head = eng_in_head;
	}
}

/* engine output -> FIFO (cpu0, every loop pass while routed) */
static void eng_pull(void)
{
	uint32_t oh = EXC->out_head;
	dsb();
	while (eng_out_tail != oh) {
		int16_t v = EXC->out[eng_out_tail++ & (ENG_RING - 1)];
		if (fifo_level() >= FIFO_N)
			pt.overflow++;
		else
			fifo[f_head++ & (FIFO_N - 1)] = v;
	}
	EXC->out_tail = eng_out_tail;
}

/* one period (cur_frames stereo frames) from the FIFO into a PCM slot */
static uint32_t fade_n;
static void fill_slot(unsigned slot)
{
	struct part_stats *q = &ps[cur_part];
	uint32_t lvl = fifo_level();
	if (lvl > cur_frames + PT_SLACK + 96) {		/* more buffered than needed (latency): drop the oldest */
		uint32_t d = lvl - cur_frames - PT_SLACK;
		q->trim += d;
		sec[nsec].trim += (uint16_t)d;
		f_tail += d;
	}
	static int16_t last;
	uint8_t *o = pcm_mem + slot * SWEET_PCM_STRIDE;
	unsigned pad = 0;
	for (unsigned f = 0; f < cur_frames; f++) {
		int32_t v;
		if (f_tail != f_head)
			v = last = fifo[f_tail++ & (FIFO_N - 1)];
		else
			v = last, pad++;
		v = v * (int32_t)parts[cur_part].gain_q8 / 256;
		int32_t a = v < 0 ? -v : v;
		if (a > PT_KNEE) {			/* soft limiter: knee + d * R / (d + R) never reaches R */
			int32_t d = a - PT_KNEE, r = 32767 - PT_KNEE;
			a = PT_KNEE + (int32_t)((int64_t)d * r / (d + r));
			v = v < 0 ? -a : a;
			q->clipped++;			/* counts limited samples */
		}
		if (fade_n < PT_FADE)
			v = v * (int32_t)fade_n / PT_FADE;
		uint16_t av = (uint16_t)(v < 0 ? -v : v);
		if (av > sec[nsec].out_peak)
			sec[nsec].out_peak = av;
		fade_n++;
		uint16_t u = (uint16_t)(int16_t)v;
		o[f * 4 + 0] = o[f * 4 + 2] = (uint8_t)u;
		o[f * 4 + 1] = o[f * 4 + 3] = (uint8_t)(u >> 8);
	}
	q->pad += pad;
	sec[nsec].pad += (uint16_t)pad;
	q->writes++;
	sec[nsec].writes++;
}

/* Session time (microseconds the session has rendered), as q6asm_get_session_time on this kernel: ASM
 * GET_MTMX_STRTR_PARAMS_V2 for module AVSYNC, param SESSION_TIME_V3 (the older GET_SESSIONTIME_V3 command is refused
 * by this firmware, run 4). Written - rendered = what sits in the DSP pipeline (our queued periods included).
 * Replies are taken here, never printed. */
#define ASM_GET_SESSIONTIME	0x10dcfu	/* ASM_SESSION_CMD_GET_MTMX_STRTR_PARAMS_V2 */
#define ASM_SESSIONTIME_RSP	0x10dd0u	/* ..._CMDRSP_... : err, param_hdr_v1 (12 bytes), session_time_v3 */
#define MTMX_AVSYNC		0x10dc6u
#define MTMX_SESSION_TIME_V3	0x12f0bu
static uint32_t st_seq;

static uint32_t le32p(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static int pt_apr_hook(const struct sweet_apr_msg *m)
{
	struct part_stats *q = &ps[cur_part];
	uint32_t op = 0, st = 0;
	if (m->opcode != ASM_SESSIONTIME_RSP) {
		if (!sweet_apr_basic_result(m, &op, &st) && op == ASM_GET_SESSIONTIME) {
			q->st_err++;			/* command refused */
			if (!q->st_err_code)
				q->st_err_code = st;
			return 1;
		}
		return 0;
	}
	if (m->payload_len < 24 || le32p(m->payload) || le32p(m->payload + 4) != MTMX_AVSYNC ||
	    le32p(m->payload + 8) != MTMX_SESSION_TIME_V3) {
		q->st_err++;
		if (!q->st_err_code)
			q->st_err_code = m->payload_len >= 4 ? le32p(m->payload) : 0xffffffffu;
		return 1;
	}
	uint64_t sess = le32p(m->payload + 16) | (uint64_t)le32p(m->payload + 20) << 32;
	uint64_t written = (uint64_t)pcm.sent * cur_frames * 1000000 / 48000;
	q->st_last_us = sess, q->st_last_written_us = (uint32_t)written;
	if (ms_since(part_t0) >= 2000) {		/* after the start-up */
		int32_t lat = (int32_t)((int64_t)written - (int64_t)sess);
		if (!q->st_n || lat < q->lat_min_us)
			q->lat_min_us = lat;
		if (!q->st_n || lat > q->lat_max_us)
			q->lat_max_us = lat;
		q->lat_sum_us += lat;
		q->st_n++;
	}
	return 1;
}

static void query_session_time(void)
{
	uint8_t b[64], p[28] = { 0 };
	const uint32_t v[7] = { 0, 0, 0, 0 /* direction RX */, MTMX_AVSYNC, MTMX_SESSION_TIME_V3, 12 + 28 };
	for (unsigned i = 0; i < 7; i++)
		p[4 * i] = (uint8_t)v[i], p[4 * i + 1] = (uint8_t)(v[i] >> 8), p[4 * i + 2] = (uint8_t)(v[i] >> 16),
		p[4 * i + 3] = (uint8_t)(v[i] >> 24);
	size_t n = sweet_apr_pack(b, sizeof(b), APR_MSG_TYPE_SEQ_CMD, 7, 0x101, 0x101, 0x7e000000u | (st_seq++ & 0xffffff),
				  ASM_GET_SESSIONTIME, p, sizeof(p));
	if (n)
		edge_apr_send(b, n);
}

/* exactly one sequencer step (in the write phase: the write for the slot just filled) */
static int pcm_send_one(void)
{
	uint8_t b[128];
	size_t n = sweet_pcm_next(&pcm, b, sizeof(b), edge_ms());
	if (!n)
		return 0;
	if (edge_apr_send(b, n)) {
		sweet_pcm_abort(&pcm, 0xfffffffdu);
		return -1;
	}
	return 1;
}

static int pt_host_ok(void) { return otg_poll(&og, PT_VBUS_MAX) == OTG_ON; }

/* the UAC1 streaming interface with an isoch IN endpoint (as usbdiag's find_capture) */
static int pt_find_capture(struct xhci_audio *a)
{
	unsigned iface = 0, alt = 0, cls = 0, sub = 0;
	for (unsigned o = 0; o + 2 <= xr.cfg_len && xr.cfg[o] >= 2; o += xr.cfg[o]) {
		const uint8_t *q = xr.cfg + o;
		if (o + q[0] > xr.cfg_len)
			break;
		if (q[1] == 4 && q[0] >= 9)
			iface = q[2], alt = q[3], cls = q[5], sub = q[6];
		else if (q[1] == 5 && q[0] >= 7 && cls == 1 && sub == 2 && alt && (q[2] & 0x80) && (q[3] & 3) == 1) {
			a->iface = (uint8_t)iface, a->alt = (uint8_t)alt, a->ep = q[2];
			a->mps = (uint16_t)(q[4] | q[5] << 8), a->interval = q[6] ? q[6] : 1;
			a->avg_len = 96, a->rate = 48000, a->fu_id = 5;
			return 1;
		}
	}
	return 0;
}

static void say(uint32_t color, const char *s)
{
	fb_color(color);
	kprintf("%5lu >>> %s\n", edge_ms(), s);
	fb_color(C_WHITE);
}

static int adsp_fatal(void)
{
	uint32_t v = 0;
	if (adsp_state(&v) == 0 && (v & 1)) {
		crash_reason();
		return 1;
	}
	return 0;
}

/* Copy the capture to the engine's private region, build its one-core map, start cpu6 and post engine_job;
 * returns 0 once the engine reports READY (weights loaded and prewarmed). */
static int eng_start(const char *namb_name)
{
	struct payload_file f;
	if (!g_payload || payload_find(g_payload, namb_name, &f))
		return -1;
	if (f.size > ENG_NAMB_MAX)
		return -2;
	memcpy((void *)(ENG_WB_PA + ENG_NAMB_OFF), f.data, (size_t)f.size);
	memset((void *)EXC, 0, sizeof(*EXC));
	EXC->namb_len = (uint32_t)f.size;
	EXC->in_gain_q16 = 65536;			/* model input: the AB13X level as captured */
	EXC->out_gain_q16 = 32768;			/* model output x 0.5 (headroom; x2 again before the limiter) */
	dsb();
	eng_ttbr = mmu_build_engine((uint64_t)(uintptr_t)_head, (uint64_t)(uintptr_t)_end);
	if (!eng_ttbr)
		return -3;
	uint32_t dummy;
	if (probe_reads(ENG_CORE, 0, 0, &dummy, 300) < 0)
		return -4;
	if (job_post(ENG_CORE, engine_job, (void *)(uintptr_t)eng_ttbr))
		return -5;
	uint64_t t = ticks();
	while (ms_since(t) < 3000 && EXC->state != ENG_READY && EXC->state != ENG_FAILED)
		edge_poll(5);
	kprintf("%5lu ENGINE CPU%u: STATE %u ERR %u NAMB %u (%u WEIGHTS), PREWARM %lu US, %lu MS AFTER THE START\n", edge_ms(),
		ENG_CORE, EXC->state, EXC->err, EXC->namb_status, EXC->weight_count,
		(unsigned long)((uint64_t)EXC->prewarm_ticks * 1000000 / tick_hz()), ms_since(t));
	return EXC->state == ENG_READY ? 0 : -6;
}

static void eng_stop(void)
{
	if (eng_rc == -99)
		return;
	EXC->stop = 1;
	dsb();
	int r = -9;
	uint64_t t = ticks();
	while (ms_since(t) < 1000 && !job_finished(ENG_CORE, &r))
		;
	kprintf("ENGINE: STOP %s (JOB RC %d), STATE %u\n", job_finished(ENG_CORE, &r) ? "DONE" : "NO ANSWER", r, EXC->state);
}

/* One part: open the ASM/ADM stream in the part's mode, stream for ms, drain and tear down. Returns NULL when it
 * ran its time, else why it stopped. Nothing is printed while streaming (a console line costs 6-14 ms, run 3). */
static const char *stream_part(unsigned k, uint32_t ms, int *fatal)
{
	struct part_stats *q = &ps[k];
	const char *why = 0;
	cur_part = k, cur_frames = parts[k].frames;
	sweet_pcm_init(&pcm, PCM_IOVA | PCM_ALIAS, AFE_PORT_ID_RX_CODEC_DMA_RX_0, AFE_PORT_INDEX_RX_CODEC_DMA_RX_0);
	sweet_pcm_set_limit(&pcm, SWEET_PCM_STREAM_LIMIT);
	pcm.max_inflight = parts[k].inflight;
	pcm.perf = parts[k].perf;
	pcm.period = cur_frames * 4;
	pcm_active = 1;
	f_tail = f_head;				/* start from fresh samples */
	pt.started = 0, fade_n = 0;
	if (parts[k].nam && eng_rc == 0) {		/* resume the rings where the engine stands */
		eng_in_head = EXC->in_tail;
		EXC->in_head = eng_in_head;
		eng_out_tail = EXC->out_head;
		EXC->out_tail = eng_out_tail;
		dsb();
		route_engine = 1;
	} else if (parts[k].nam) {
		q->no_engine = 1;			/* the engine did not load: clean sound rather than none */
	}
	q->gap_min_us = 0xffffffffu;
	uint64_t t0 = ticks(), t_otg = t0, t_adsp = t0, t_sec = t0, t_st = t0, t_loop = t0, t_last_done = 0, t_first = 0;
	part_t0 = t0;
	unsigned done_seen = 0;
	uint32_t prefill = parts[k].inflight * cur_frames + PT_SLACK;
	sec[nsec].part = (uint8_t)k;
	while (ms_since(t0) < ms) {
		uint64_t t_now = ticks();
		uint32_t lm = (uint32_t)((t_now - t_loop) * 1000 / tick_hz());
		if (lm > sec[nsec].loop_max_ms)
			sec[nsec].loop_max_ms = (uint16_t)lm;
		t_loop = t_now;
		xhci_audio_poll(cap_packet);
		if (route_engine)
			eng_pull();
		edge_poll(0);
		if (pcm.completed != done_seen) {
			uint64_t now = ticks();
			if (t_last_done && pcm.completed == done_seen + 1) {
				uint32_t us = (uint32_t)((now - t_last_done) * 1000000 / tick_hz());
				if (us > q->gap_max_us)
					q->gap_max_us = us;
				if (us < q->gap_min_us)
					q->gap_min_us = us;
				if (us / 1000 > sec[nsec].gap_max_ms)
					sec[nsec].gap_max_ms = (uint16_t)(us / 1000);
			}
			sec[nsec].done += (uint16_t)(pcm.completed - done_seen);
			t_last_done = now;
			done_seen = pcm.completed;
		}
		if (sweet_pcm_streaming(&pcm)) {
			int slot;
			while ((slot = sweet_pcm_free_slot(&pcm)) >= 0) {
				if (!pt.started) {
					if (fifo_level() < prefill)
						break;
					pt.started = 1;
					t_first = ticks();
					if (!pt.t_first_write)
						pt.t_first_write = t_first;
				}
				fill_slot((unsigned)slot);
				if (pcm_send_one() <= 0)
					break;
			}
			if (pt.started && ms_since(t_st) >= 250) {
				t_st = ticks();
				query_session_time();
			}
		} else {
			pcm_pump();
		}
		uint32_t lvl = fifo_level();
		if (lvl < sec[nsec].fifo_min)
			sec[nsec].fifo_min = (uint16_t)lvl;
		if (lvl > sec[nsec].fifo_max)
			sec[nsec].fifo_max = (uint16_t)(lvl > 0xffff ? 0xffff : lvl);
		if (pcm.failed) {
			why = "PCM FAILED";
			break;
		}
		if (ms_since(t_otg) >= 20) {
			t_otg = ticks();
			if (otg_poll(&og, PT_VBUS_MAX) != OTG_ON) {
				why = og.why_off ? og.why_off : "VBUS OFF";
				break;
			}
		}
		if (ms_since(t_adsp) >= 100) {
			t_adsp = ticks();
			if (adsp_fatal()) {
				*fatal = 1;
				why = "ADSP FATAL";
				break;
			}
		}
		if (ms_since(t_sec) >= 1000) {
			t_sec += tick_hz();
			if (nsec + 1 < PT_SECS) {
				nsec++;
				sec[nsec].fifo_min = 0xffff;
				sec[nsec].part = (uint8_t)k;
			}
		}
	}
	q->streamed_ms = t_first ? (uint32_t)ms_since(t_first) : 0;
	route_engine = 0;
	/* drain the queued writes, then the ordered teardown (pause, close, ADM close, unmap) */
	sweet_pcm_stop(&pcm);
	uint64_t t = ticks();
	while (!pcm.done && ms_since(t) < 3000) {
		xhci_audio_poll(cap_packet);
		edge_poll(1);
		pcm_pump();
	}
	pcm_active = 0;
	q->sent = pcm.sent, q->completed = pcm.completed, q->status = pcm.status, q->failed = pcm.failed;
	q->adm_default = pcm.adm_default, q->done = pcm.done;
	q->why = why ? why : !pcm.done ? "TEARDOWN TIMEOUT" : "TIME";
	if (!why && (!pcm.done || pcm.failed))
		why = "PCM TEARDOWN";
	if (nsec + 1 < PT_SECS) {			/* the next part starts on a new line of the table */
		nsec++;
		sec[nsec].fifo_min = 0xffff;
	}
	return why;
}

/* Returns 0 when the passthrough ran its full time; otherwise the step it stopped at (> 0). */
static int stage3p(void)
{
	int rc = 0, host_rc = -99, au_rc = -99, found = 0, restart = -99, fatal = 0;
	uint32_t fsr = 0;
	const char *why_end = "TIME";
	if (spmi_init())
		return 1;
	for (unsigned i = 0; i < SWEET_PCM_SLOTS; i++)
		memset(pcm_mem + i * SWEET_PCM_STRIDE, 0, SWEET_PCM_STRIDE);
	eng_rc = eng_start("a2full.namb");
	kprintf("%5lu ENGINE: START %d\n", edge_ms(), eng_rc);
	int u = out_up(PT_DIGITAL_DB, PT_ANALOG_VOL);
	kprintf("%5lu OUTPUT: %d (0 = HEADPHONE PATH UP, PCM BUFFER MAPPED)\n", edge_ms(), u);
	if (u)
		return 2;

	/* the PC must go before we may become the source */
	say(C_YELLOW, "PHASE B: HEADPHONES IN THE 3.5 MM JACK (NOT ON YOUR EARS YET). NOW UNPLUG THE PC CABLE (WAITING UP TO 300 S)");
	uint64_t t = ticks();
	int vin = 1;
	while (ms_since(t) < 300000 && (vin = otg_vbus_in()) != 0)
		edge_poll(20);
	if (vin != 0) {
		rc = 3;
		why_end = "PC NOT UNPLUGGED";
		goto out_off;
	}
	edge_poll(500);					/* let the cable go completely */
	if (otg_begin(&og)) {
		rc = 4;
		why_end = "SOURCE ROLE NOT SET";
		goto out_off;
	}
	fb_color(C_YELLOW);
	kprintf("%5lu >>> PHASE S: PLUG THE AB13X IN (GUITAR CONNECTED). WHEN THE SCREEN SAYS PLAY, PUT THE HEADPHONES ON "
		"CAREFULLY AND PLAY FOR %u S (WAITING UP TO 120 S)\n", edge_ms(), PT_MS / 1000);
	fb_color(C_WHITE);
	t = ticks();
	while (ms_since(t) < 120000 && otg_poll(&og, PT_VBUS_MAX) == OTG_WAIT_SINK)
		edge_poll(5);
	if (og.state != OTG_ON) {
		rc = 5;
		why_end = og.why_off ? og.why_off : "NO SINK IN 120 S";
		goto vbus_off;
	}
	t = ticks();
	while (ms_since(t) < 300 && otg_poll(&og, PT_VBUS_MAX) == OTG_ON)
		edge_poll(5);
	usbnet_stop();
	host_rc = xhci_probe(&xr, pt_host_ok);
	if (host_rc) {
		rc = 6;
		why_end = "ENUMERATION";
		goto host_off;
	}
	found = pt_find_capture(&au);
	au_rc = found ? xhci_audio_start(&au) : -98;
	if (au_rc) {
		rc = 7;
		why_end = "CAPTURE START";
		goto host_off;
	}

	apr_hook = pt_apr_hook;
	fb_color(C_GREEN);
	kprintf("%5lu >>> PLAY! %u S: %s%s\n", edge_ms(), PT_MS / 1000, parts[0].name,
		parts[0].nam && eng_rc ? " - ENGINE NOT LOADED, CLEAN SOUND" : "");
	fb_color(C_WHITE);
	sec[0].fifo_min = 0xffff;
	for (unsigned k = 0; k < PT_PARTS && !fatal; k++) {
		if (k) {
			fb_color(C_GREEN);
			kprintf("%5lu >>> PART %u: %s\n", edge_ms(), k + 1, parts[k].name);
			fb_color(C_WHITE);
		}
		const char *w = stream_part(k, PT_PART_MS, &fatal);
		if (w) {
			why_end = w;
			break;
		}
	}
	apr_hook = 0;
	pt.t_end = ticks();
	if (fatal || strcmp(why_end, "TIME"))
		rc = 8;
	fsr = out_fault();
host_off:
	xhci_stop();
	eng_stop();
vbus_off:
	otg_off(&og, why_end);
	otg_end(&og);
out_off:
	out_down();
	restart = usbnet_restart();
	say(C_YELLOW, "DONE. UNPLUG THE AB13X, THEN PLUG THE PC CABLE BACK IN (WAITING UP TO 180 S)");
	t = ticks();
	while (ms_since(t) < 180000 && !usbnet_ready())
		edge_poll(5);
	edge_poll(1000);
	usbnet_flush(3000);

	/* report (now on the PC as well) */
	kprintf("PASSTHROUGH: RC %d, END BECAUSE %s; HOST RC %d STAGE %d; CAPTURE START %d (FOUND %d IF %u ALT %u EP %x MPS %u); "
		"USB LOG RESTART %d\n", rc, why_end, host_rc, xr.stage, au_rc, found, au.iface, au.alt, au.ep, au.mps,
		restart);
	kprintf("OTG: BEGIN %d, VBUS ON %lu MS, OFF BECAUSE %s, RESTORED %s; %u POLLS, SLOWEST %u US, READ ERRORS %u\n",
		og.rc_begin, og.t_on && og.t_off > og.t_on ? (unsigned long)((og.t_off - og.t_on) * 1000 / tick_hz()) : 0ul,
		og.why_off ? og.why_off : "-", og.restored ? "YES" : "NO - CHECK", og.polls, og.max_poll_us,
		og.read_errors);
	kprintf("FRAME CLOCK: MOCK UTMI CFG %x -> %x (RC %d); EP0 HALTS RECOVERED %u; SPEED %d\n", xr.utmi_cfg_found,
		xr.utmi_cfg_set, xr.utmi_rc, xr.ep0_errors, xr.speed);
	kprintf("CAPTURE: RATE READ %u, FU5 MUTE %u VOLUME %d; %u PACKETS (%u SKIPPED, %u ZERO-LENGTH, %u BAD), %u SAMPLES IN, "
		"%u FIFO OVERFLOW\n", au.rate_read, au.mute, au.vol, pt.pkts, pt.skipped, pt.zero_len, pt.cc_bad,
		pt.samples_in, pt.overflow);
	if (eng_rc == 0) {
		uint64_t hz = tick_hz();
		volatile struct eng_ex *e = EXC;
		uint32_t blocks = e->blocks, mx = e->blk_max_ticks, clip = e->clipped, ovr = e->in_overrun;
		uint64_t sum = e->blk_sum_ticks;
		kprintf("ENGINE (A2-FULL ON CPU%u): %u BLOCKS OF %u, PER BLOCK MEAN %lu US MAX %lu US (BUDGET %u US), "
			"%u CLIPPED, %u INPUT OVERRUNS\n", ENG_CORE, blocks, ENG_BLOCK,
			blocks ? (unsigned long)(sum * 1000000 / hz / blocks) : 0ul, (unsigned long)((uint64_t)mx * 1000000 / hz),
			ENG_BLOCK * 1000 / 48, clip, ovr);
	}
	kprintf("OUT: CODEC DIGITAL %d DB, HPH VOLUME %u, SOFT LIMITER ABOVE %u; FIFO SLACK %u SAMPLES; SMMU FSR %x; FIRST WRITE %lu MS AFTER "
		"THE FIRST PACKET\n", PT_DIGITAL_DB, PT_ANALOG_VOL, PT_KNEE, PT_SLACK, fsr,
		pt.t_first_write ? (unsigned long)((pt.t_first_write - pt.t_first_pkt) * 1000 / tick_hz()) : 0ul);
	for (unsigned k = 0; k < PT_PARTS; k++) {
		struct part_stats *q = &ps[k];
		if (q->no_engine)
			kprintf("PART %u: ENGINE NOT LOADED (START %d): PLAYED CLEAN\n", k + 1, eng_rc);
		kprintf("PART %u (%s): END %s; PCM %s FAILED %u STATUS %x SENT %u COMPLETED %u%s; %u MS STREAMED\n", k + 1,
			parts[k].name, q->why ? q->why : "NOT RUN", q->done ? "DONE" : "NOT DONE", q->failed, q->status, q->sent,
			q->completed, q->adm_default ? " (DEFAULT TOPO)" : "", q->streamed_ms);
		kprintf("PART %u: GAIN X%u/256, %u WRITES, %u PADDED, %u TRIMMED, %u LIMITED; WRITE-DONE GAP %u..%u US\n", k + 1,
			parts[k].gain_q8, q->writes,
			q->pad, q->trim, q->clipped, q->gap_min_us == 0xffffffffu ? 0 : q->gap_min_us, q->gap_max_us);
		kprintf("PART %u: DSP PIPELINE (WRITTEN - SESSION TIME) %d..%d US, MEAN %d US OVER %u READINGS (%u REFUSED); "
			"FIRST ERROR %x; LAST SESSION %lu US OF %u WRITTEN\n", k + 1, q->lat_min_us, q->lat_max_us,
			q->st_n ? (int)(q->lat_sum_us / q->st_n) : 0, q->st_n, q->st_err, q->st_err_code,
			(unsigned long)q->st_last_us, q->st_last_written_us);
	}
	rpc_line();
	kprintf("PER SECOND: S PART FIFO-MIN FIFO-MAX IN-PEAK PKTS WRITES DONE PAD TRIM MAX-DONE-GAP-MS BAD LOOP-MAX-MS "
		"OUT-PEAK\n");
	for (unsigned i = 0; i <= nsec && i < PT_SECS; i++) {
		kprintf("P %2u %u %5u %5u %5u %4u %3u %3u %4u %4u %3u %3u %3u %5u\n", i, sec[i].part + 1,
			sec[i].fifo_min == 0xffff ? 0 : sec[i].fifo_min, sec[i].fifo_max, sec[i].peak_in, sec[i].pkts,
			sec[i].writes, sec[i].done, sec[i].pad, sec[i].trim, sec[i].gap_max_ms, sec[i].bad,
			sec[i].loop_max_ms, sec[i].out_peak);
		if ((i & 7) == 7)
			usbnet_flush(500);
	}
	usbnet_flush(2000);
	if (fatal)
		return 9;
	return rc;
}
