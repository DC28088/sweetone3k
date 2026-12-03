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
#include "ui.h"
#include "../../platform/touch.h"

#define PT_PARTS	1		/* parts[] below; A/B comparisons (runs 4-6) = more entries */
#define PT_PART_MS	1800000		/* at most 30 min; the STOP button ends it (no touch: PT_NOTOUCH_MS) */
#define PT_NOTOUCH_MS	120000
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
#define UI_CORE		3		/* the UI's core: screen + touchscreen */
#define BT_CORE		4		/* the Bluetooth host (A2DP sink): MMU off, quiet */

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
	int no_engine, stopped;
	uint32_t toggles;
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

static struct ui_shared ui;
static int touch_rc = -99, ui_rc = -99, ui_bypass;	/* ui_bypass: the routing cpu0 has applied */
static uint32_t lv_in, lv_out, lv_lim, glitches;
static int32_t lat_last_us;

static const uint32_t db_q12[61] = {	/* 10^(dB/20) x 4096, dB = -30..+30 */
	130, 145, 163, 183, 205, 230, 258, 290, 325, 365,
	410, 460, 516, 579, 649, 728, 817, 917, 1029, 1154,
	1295, 1453, 1631, 1830, 2053, 2303, 2584, 2900, 3254, 3651,
	4096, 4596, 5157, 5786, 6492, 7284, 8173, 9170, 10289, 11544,
	12953, 14533, 16306, 18296, 20529, 23034, 25844, 28997, 32536, 36506,
	40960, 45958, 51566, 57858, 64917, 72838, 81726, 91698, 102887, 115441,
	129527,
};
static uint32_t db_lin(int32_t db) { return db_q12[(db < -30 ? -30 : db > 30 ? 30 : db) + 30]; }

/*
 * Noise gate on the raw input (before the drive and the amp model): envelope = |x| averaged over ~10 ms (one
 * pole, 512 samples), open above the threshold, close 4 dB lower after a 60 ms hold; gain rises in 1 ms and falls
 * over 100 ms. Thresholds from the measured AB13X floor (muted strings: -52 dBFS mean, playing p10: -41).
 */
#define GATE_HYST_DB	4
#define GATE_HOLD	7200		/* samples, 150 ms (UI run 2: 60 ms + 100 ms linear "cuts off very sharply") */
#define GATE_ATT	341		/* Q15 per sample: 0 -> 1 in 96 samples (2 ms) */
#define GATE_REL_SHIFT	12		/* release: exponential, tau 4096 samples (85 ms): -40 dB after ~400 ms */
static struct {
	int32_t db;			/* threshold the state below was computed for */
	uint64_t env, open_thr, close_thr;	/* Q8 mean |x| */
	uint32_t g, hold;		/* Q15 gain */
	int open;
	uint32_t open_samples, samples;
} gt = { .db = 1 };
static int32_t gain_db_cur = 99;
static uint32_t gain_q12 = 4096;

static uint64_t mean_thr_q8(int32_t db)	/* 32768 x 10^(db/20), Q8 */
{
	uint64_t t = 32768ull << 24;
	for (int32_t k = 0; k < -db && k < 120; k++)
		t = t * 58409 >> 16;
	return t >> 16;
}

static int32_t gate(int32_t v)
{
	int32_t db = ui.gate_db;
	if (db == UI_GATE_OFF) {
		gt.open = 1, gt.g = 32768;
		return v;
	}
	if (db != gt.db) {
		gt.db = db;
		gt.open_thr = mean_thr_q8(db);
		gt.close_thr = mean_thr_q8(db - GATE_HYST_DB);
	}
	uint64_t a = (uint64_t)(v < 0 ? -v : v) << 8;
	gt.env = a > gt.env ? gt.env + ((a - gt.env) >> 9) : gt.env - ((gt.env - a) >> 9);
	if (gt.env > gt.open_thr || (gt.open && gt.env > gt.close_thr)) {
		gt.open = 1;
		gt.hold = GATE_HOLD;
	} else if (gt.hold) {
		gt.hold--;
	} else {
		gt.open = 0;
	}
	if (gt.open)
		gt.g = gt.g + GATE_ATT > 32768 ? 32768 : gt.g + GATE_ATT;
	else
		gt.g = gt.g > 1 ? gt.g - (gt.g >> GATE_REL_SHIFT) - 1 : 0;
	gt.samples++;
	gt.open_samples += (uint32_t)gt.open;
	return (int32_t)(((int64_t)v * gt.g) >> 15);
}

static uint32_t fifo_level(void) { return f_head - f_tail; }

static void cap_packet(const uint8_t *p, unsigned len, unsigned cc)
{
	if (!p || (cc != 1 && cc != 13)) {
		pt.cc_bad++;
		glitches++;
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
		if (a > lv_in)
			lv_in = a;
		pt.samples_in++;
		if (ui.gain_db != gain_db_cur) {
			gain_db_cur = ui.gain_db;
			gain_q12 = db_lin(gain_db_cur);
		}
		int32_t g = (int32_t)(((int64_t)gate(v) * gain_q12) >> 12);	/* gate, then drive */
		v = (int16_t)(g > 32767 ? 32767 : g < -32767 ? -32767 : g);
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

/* ---- backing track over Bluetooth (B3, see a2dp.h) ---- */
#include "a2dp.h"
#include "../../platform/bt.h"
#include "../../platform/bthost.h"
#define A2 ((struct a2dp_ex *)(ENG_NC_PA + A2DP_OFF))

static struct bt_info bti;
static int bt_rc = -99, btjob_rc = -99;
static volatile uint32_t bt_run;

/* Bluetooth core: one media packet (SBC frames) into a slot for the engine core */
static void bt_media(const uint8_t *sbc, unsigned len, unsigned frames, uint32_t ts)
{
	(void)frames, (void)ts;
	struct a2dp_ex *a = A2;
	uint32_t h = a->pkt_head;
	if (h - a->pkt_tail >= A2DP_SLOTS || len > A2DP_SLOT) {
		a->pkt_dropped++;
		return;
	}
	memcpy((void *)a->pkt[h % A2DP_SLOTS], sbc, len);
	a->len[h % A2DP_SLOTS] = len;
	a->rate = bthost_config()->rate;
	dsb();
	a->pkt_head = h + 1;
}

/* ---- PC control over Bluetooth (C1; protocol: docs/03-bt-control.md). Runs on the Bluetooth core. ---- */
#define CTL_RAM_OFF	0x1000000u		/* uploaded captures: UI_MODELS slots of ENG_STAGE_MAX (NC region) */
#define CTL_RX_OFF	0x1400000u		/* the upload being received */
#define CTL_VER		1
#define CTL_NAME_MAX	23		/* model_name[24]; tonemgr names are <= 18 + " LITE" */
#define CTL_RAM(k)	((uint8_t *)(ENG_NC_PA + CTL_RAM_OFF + (uint64_t)(k) * ENG_STAGE_MAX))
enum { CTL_HELLO = 1, CTL_PUT_BEGIN, CTL_PUT_DATA, CTL_PUT_END, CTL_SELECT, CTL_SET };
enum { CS_OK, CS_BAD, CS_NOT_PLAYING, CS_TOO_BIG, CS_OFFSET, CS_CRC, CS_NOT_NAMB, CS_FULL, CS_NO_UPLOAD };
static struct {
	uint32_t len, got, active;
	char name[24];
	uint32_t puts, fails;
} up;
static uint8_t ctl_buf[700];

static uint32_t rd_le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr_le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24); }

static uint32_t crc32_bytes(const volatile uint8_t *p, uint32_t n)	/* zlib's CRC-32 */
{
	uint32_t c = 0xffffffffu;
	for (uint32_t i = 0; i < n; i++) {
		c ^= p[i];
		for (int k = 0; k < 8; k++)
			c = c >> 1 ^ (0xedb88320u & (0u - (c & 1)));
	}
	return ~c;
}

static int ram_slot_of(uint32_t i)			/* which upload slot capture i lives in, or -1 (payload) */
{
	uintptr_t d = (uintptr_t)ui.model_data[i], b = (uintptr_t)CTL_RAM(0);
	return d >= b && d < b + (uintptr_t)UI_MODELS * ENG_STAGE_MAX ? (int)((d - b) / ENG_STAGE_MAX) : -1;
}

/* status: version, flags (1 playing, 2 loading, 4 last load failed), captures, current, engine kind, gain, gate,
 * vol, track (signed dB), Bluetooth state, then each capture: name length, name, flags (1 = uploaded), size */
static unsigned ctl_status(uint8_t *o, unsigned max)
{
	unsigned n = 0;
	o[n++] = CTL_VER;
	o[n++] = (uint8_t)((ui.run ? 1 : 0) | (ui.remote_sel || ui.remote_load == 1 ? 2 : 0) | (ui.remote_load == 3 ? 4 : 0));
	o[n++] = (uint8_t)ui.nmodels, o[n++] = (uint8_t)ui.model_idx, o[n++] = (uint8_t)EXC->kind;
	o[n++] = (uint8_t)(int8_t)ui.gain_db, o[n++] = (uint8_t)(int8_t)ui.gate_db, o[n++] = (uint8_t)(int8_t)ui.vol_db;
	o[n++] = (uint8_t)(int8_t)ui.trk_db, o[n++] = (uint8_t)A2->state;
	for (uint32_t i = 0; i < ui.nmodels && i < UI_MODELS; i++) {
		unsigned l = (unsigned)strlen((const char *)ui.model_name[i]);
		if (n + 6 + l > max)
			break;
		o[n++] = (uint8_t)l;
		memcpy(o + n, (const void *)ui.model_name[i], l), n += l;
		o[n++] = ram_slot_of(i) >= 0;
		wr_le32(o + n, ui.model_len[i]), n += 4;
	}
	return n;
}

static int32_t clamp_db(int32_t v, int32_t lo, int32_t hi, int32_t off)
{
	if (off && v < lo)			/* below the range: OFF (as one tap below the lowest step) */
		return off;
	return v < lo ? lo : v > hi ? hi : v;
}

static void bt_ctl(const uint8_t *m, unsigned n)
{
	unsigned mtu = bthost_ctl_mtu();
	if (n < 2 || mtu < 16)
		return;
	uint8_t cmd = m[0], seq = m[1], st = CS_OK;
	const uint8_t *p = m + 2;
	unsigned pn = n - 2, rn = 0;
	uint8_t *r = ctl_buf + 3;			/* reply payload */
	unsigned rmax = (mtu < sizeof(ctl_buf) ? mtu : sizeof(ctl_buf)) - 3;
	int playing = ui.run && !ui.exited;
	switch (cmd) {
	case CTL_HELLO:
		rn = ctl_status(r, rmax);
		break;
	case CTL_PUT_BEGIN:			/* total length u32, name */
		if (!playing)
			st = CS_NOT_PLAYING;
		else if (pn < 5 || pn - 4 > CTL_NAME_MAX)
			st = CS_BAD;
		else if (rd_le32(p) > ENG_STAGE_MAX || rd_le32(p) < 64)
			st = CS_TOO_BIG;
		else {
			up.len = rd_le32(p), up.got = 0, up.active = 1;
			unsigned l = pn - 4;
			for (unsigned i = 0; i < l; i++) {	/* the screen font: upper case, '_' as a space */
				char c = (char)p[4 + i];
				up.name[i] = c >= 'a' && c <= 'z' ? (char)(c - 32) : c == '_' ? ' ' : c < 32 || c > 126 ? '?' : c;
			}
			up.name[l] = 0;
		}
		break;
	case CTL_PUT_DATA:			/* offset u32, bytes */
		if (!up.active)
			st = CS_NO_UPLOAD;
		else if (pn < 4 || rd_le32(p) != up.got)
			st = CS_OFFSET;
		else if (up.got + (pn - 4) > up.len)
			st = CS_TOO_BIG;
		else {
			memcpy((void *)(ENG_NC_PA + CTL_RX_OFF + up.got), p + 4, pn - 4);
			up.got += pn - 4;
		}
		wr_le32(r, up.got), rn = 4;
		break;
	case CTL_PUT_END: {			/* CRC-32 of the whole file */
		const volatile uint8_t *rx = (const volatile uint8_t *)(ENG_NC_PA + CTL_RX_OFF);
		int slot = -1;
		uint32_t idx = ui.nmodels;
		if (!up.active)
			st = CS_NO_UPLOAD;
		else if (pn < 4 || up.got != up.len)
			st = CS_OFFSET;
		else if (crc32_bytes(rx, up.len) != rd_le32(p))
			st = CS_CRC;
		else if (rd_le32((const uint8_t *)rx) != 0x4e414d42u)	/* "NAMB" (the engine checks the rest) */
			st = CS_NOT_NAMB;
		else if (!playing)
			st = CS_NOT_PLAYING;
		if (st == CS_OK) {
			for (uint32_t i = 0; i < ui.nmodels; i++)	/* same name, uploaded before: replace it */
				if (ram_slot_of(i) >= 0 && !strcmp((const char *)ui.model_name[i], up.name))
					idx = i, slot = ram_slot_of(i);
			if (slot < 0) {
				for (int s = 0; s < (int)UI_MODELS && slot < 0; s++) {
					int used = 0;
					for (uint32_t i = 0; i < ui.nmodels; i++)
						used |= ram_slot_of(i) == s;
					if (!used)
						slot = s;
				}
				if (ui.nmodels >= UI_MODELS || slot < 0)
					st = CS_FULL;
			}
		}
		if (st == CS_OK) {
			memcpy(CTL_RAM(slot), (const void *)rx, up.len);
			ui.model_len[idx] = up.len;
			if (idx == ui.nmodels) {
				memcpy((void *)ui.model_name[idx], up.name, sizeof(up.name));
				ui.model_data[idx] = CTL_RAM(slot);
				dsb();
				ui.nmodels = idx + 1;
			}
			up.puts++;
			r[0] = (uint8_t)idx, rn = 1;
		} else
			up.fails++;
		up.active = 0;
		break;
	}
	case CTL_SELECT:			/* capture index */
		if (!playing)
			st = CS_NOT_PLAYING;
		else if (pn < 1 || p[0] >= ui.nmodels)
			st = CS_BAD;
		else {
			ui.remote_load = 1;
			dsb();
			ui.remote_sel = p[0] + 1u;
		}
		break;
	case CTL_SET:				/* gain, gate, vol, track: signed dB, 127 = unchanged */
		if (!playing)
			st = CS_NOT_PLAYING;
		else if (pn < 4)
			st = CS_BAD;
		else {
			int8_t v[4] = { (int8_t)p[0], (int8_t)p[1], (int8_t)p[2], (int8_t)p[3] };
			if (v[0] != 127)
				ui.gain_db = clamp_db(v[0], UI_GAIN_MIN, UI_GAIN_MAX, 0);
			if (v[1] != 127)
				ui.gate_db = clamp_db(v[1], UI_GATE_MIN, UI_GATE_MAX, UI_GATE_OFF);
			if (v[2] != 127)
				ui.vol_db = clamp_db(v[2], UI_VOL_MIN, UI_VOL_MAX, 0);
			if (v[3] != 127)
				ui.trk_db = clamp_db(v[3], UI_TRK_MIN, UI_TRK_MAX, UI_TRK_OFF);
			dsb();
			ui.remote_seq++;
		}
		break;
	default:
		st = CS_BAD;
		break;
	}
	if (cmd != CTL_HELLO && st == CS_OK && cmd != CTL_PUT_DATA && cmd != CTL_PUT_END)
		rn = ctl_status(r, rmax);	/* SELECT / SET / PUT_BEGIN answer with the new state */
	ctl_buf[0] = (uint8_t)(cmd | 0x80), ctl_buf[1] = seq, ctl_buf[2] = st;
	bthost_ctl_send(ctl_buf, 3 + rn);
}

static int bt_job(void *arg)
{
	(void)arg;
	struct a2dp_ex *a = A2;
	unsigned starts = 0;
	while (bt_run) {
		bthost_poll();
		const struct bthost_stats *h = bthost_stats();
		if (h->starts != starts) {
			starts = h->starts;
			a->epoch++;
		}
		a->state = bthost_streaming() ? BTS_STREAMING : bthost_connected() ? BTS_CONNECTED : BTS_WAITING;
		a->ctl_open = (uint32_t)bthost_ctl_open();
	}
	bthost_shutdown();
	a->state = BTS_OFF;
	return 0;
}

/* cpu0, before the passthrough: controller up (firmware from the payload), host up, then the Bluetooth core takes
 * over (from then on bt.c / bthost.c print nothing). ~3 s. 0 = discoverable as SWEETONE3K. */
static int pt_bt_start(void)
{
	struct payload_file fw, nvm;
	memset((void *)A2, 0, sizeof(struct a2dp_ex));
	if (!g_payload || payload_find(g_payload, "bt/crbtfw21.tlv", &fw) || payload_find(g_payload, "bt/crnv21.bin", &nvm))
		return -201;
	int rc = bt_open(&bti);
	if (!rc)
		rc = bt_power_on(&bti);
	if (!rc)
		rc = bt_setup(&bti, fw.data, (uint32_t)fw.size, nvm.data, (uint32_t)nvm.size, 3000000u, 1);
	if (rc)
		return rc;
	if (bthost_init("SWEETONE3K"))
		return -202;
	bthost_on_media(bt_media);
	bthost_on_ctl(bt_ctl);
	A2->state = BTS_WAITING;
	bt_quiet = 1;
	bt_run = 1;
	dsb();
	uint32_t d;
	if (probe_reads(BT_CORE, 0, 0, &d, 300) < 0 || job_post(BT_CORE, bt_job, 0)) {
		bt_run = 0;
		bt_quiet = 0;
		A2->state = BTS_OFF;
		return -203;
	}
	return 0;
}

static void pt_bt_stop(void)
{
	if (bt_rc)
		return;
	bt_run = 0;
	dsb();
	uint64_t t = ticks();
	while (ms_since(t) < 4000 && !job_finished(BT_CORE, &btjob_rc))
		;
	bt_quiet = 0;
}

/* cpu0: the track at 48 kHz from the engine core (one uncached read per frame); a gap fades the last sample */
static uint32_t trk_tail;
static int32_t trk_hold[2];
static uint32_t lv_trk;
static int32_t limit(int32_t v, struct part_stats *q)
{
	int32_t a = v < 0 ? -v : v;
	if (a > PT_KNEE) {			/* soft limiter: knee + d * R / (d + R) never reaches R */
		int32_t d = a - PT_KNEE, r = 32767 - PT_KNEE;
		a = PT_KNEE + (int32_t)((int64_t)d * r / (d + r));
		v = v < 0 ? -a : a;
		q->clipped++;			/* counts limited samples */
		lv_lim = 1;
	}
	return v;
}

/* one period (cur_frames stereo frames) from the FIFO into a PCM slot, the backing track mixed in */
#define PT_REFADE	240			/* frames (5 ms) of fade-in after a gap */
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
	static uint32_t refade = PT_REFADE;
	uint8_t *o = pcm_mem + slot * SWEET_PCM_STRIDE;
	unsigned pad = 0;
	struct a2dp_ex *ta = A2;
	uint32_t t_head = ta->out_head;
	if (t_head - trk_tail > A2DP_OUT)		/* the engine restarted the ring */
		trk_tail = t_head;
	uint32_t tg = ui.trk_db == UI_TRK_OFF ? 0 : db_lin(ui.trk_db);	/* Q12 */
	for (unsigned f = 0; f < cur_frames; f++) {
		int32_t v;
		if (f_tail != f_head) {
			v = last = fifo[f_tail++ & (FIFO_N - 1)];
			if (refade < PT_REFADE)		/* back after a gap: fade in */
				v = v * (int32_t)refade++ / PT_REFADE;
		} else {				/* a gap (e.g. a capture switch): fade the held sample out */
			v = last, pad++, refade = 0;
			last = (int16_t)(last * 31 / 32);
		}
		v = (int32_t)(((int64_t)v * (route_engine ? parts[cur_part].gain_q8 : 512) * db_lin(ui.vol_db)) >> 20);
		/* amp x4, bypass (clean) x2, then VOL; Q8 x Q12 */
		int32_t tl, tr;
		if (trk_tail != t_head) {
			uint32_t tv = ta->out[trk_tail++ & (A2DP_OUT - 1)];
			trk_hold[0] = (int16_t)(tv & 0xffff), trk_hold[1] = (int16_t)(tv >> 16);
		} else {
			trk_hold[0] = trk_hold[0] * 31 / 32, trk_hold[1] = trk_hold[1] * 31 / 32;
		}
		tl = trk_hold[0], tr = trk_hold[1];
		tl = (int32_t)((int64_t)tl * tg >> 12), tr = (int32_t)((int64_t)tr * tg >> 12);
		uint32_t at = (uint32_t)(tl < 0 ? -tl : tl) | (uint32_t)(tr < 0 ? -tr : tr);
		if (at > lv_trk)
			lv_trk = at;
		int32_t ch[2] = { limit(v + tl, q), limit(v + tr, q) };
		for (unsigned c = 0; c < 2; c++) {
			int32_t x = ch[c];
			if (fade_n < PT_FADE)
				x = x * (int32_t)fade_n / PT_FADE;
			uint16_t av = (uint16_t)(x < 0 ? -x : x);
			if (av > sec[nsec].out_peak)
				sec[nsec].out_peak = av;
			if (av > lv_out)
				lv_out = av;
			uint16_t u = (uint16_t)(int16_t)x;
			o[f * 4 + 2 * c] = (uint8_t)u;
			o[f * 4 + 2 * c + 1] = (uint8_t)(u >> 8);
		}
		fade_n++;
	}
	ta->out_tail = trk_tail;
	q->pad += pad;
	sec[nsec].pad += (uint16_t)pad;
	if (fade_n > 48000 && (pad || lvl > cur_frames + PT_SLACK + 96))	/* after the first second */
		glitches++;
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
		lat_last_us = lat;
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

/* The captures in the payload: the user's own (local/models -> "m/X.namb") first, then upstream's two examples. */
static unsigned nmodels;

static void models_scan(void)
{
	nmodels = 0;
	uint32_t n = g_payload ? payload_count(g_payload) : 0;
	for (int pass = 0; pass < 2; pass++)
		for (uint32_t i = 0; i < n && nmodels < UI_MODELS; i++) {
			const char *nm;
			struct payload_file f;
			if (payload_entry(g_payload, i, &nm, &f) || f.size > ENG_STAGE_MAX)
				continue;
			size_t l = strlen(nm);
			if (l < 6 || strcmp(nm + l - 5, ".namb"))
				continue;
			int user = nm[0] == 'm' && nm[1] == '/';
			if (user != (pass == 0))
				continue;
			char *o = (char *)ui.model_name[nmodels];
			if (!strcmp(nm, "a2full.namb"))
				memcpy(o, "A2-FULL EXAMPLE", 16);
			else if (!strcmp(nm, "a2lite.namb"))
				memcpy(o, "A2-LITE EXAMPLE", 16);
			else {				/* "m/07-my_capture.namb" -> "MY CAPTURE" */
				const char *q = nm + (user ? 2 : 0);
				if (q[0] >= '0' && q[0] <= '9' && q[1] >= '0' && q[1] <= '9' && q[2] == '-')
					q += 3;		/* tonemgr's order prefix */
				size_t k = 0, e = l - 5 - (size_t)(q - nm);
				for (; k < e && k < sizeof(ui.model_name[0]) - 1; k++) {
					char c = q[k];
					o[k] = c >= 'a' && c <= 'z' ? (char)(c - 32) : c == '_' ? ' ' : c;
				}
				o[k] = 0;
			}
			ui.model_data[nmodels] = f.data;
			ui.model_len[nmodels] = (uint32_t)f.size;
			nmodels++;
		}
	ui.nmodels = nmodels;
}

/* Stage capture k (non-cacheable staging area) and ask the engine to load it. Any MMU-off core may call this. */
static void eng_stage(unsigned k)
{
	memcpy((void *)(ENG_NC_PA + ENG_STAGE_OFF), ui.model_data[k], ui.model_len[k]);
	EXC->load_len = ui.model_len[k];
	dsb();
	EXC->load_req = EXC->load_req + 1;
	dsb();
}

/* Build the engine core's one-core map, start cpu6 and post engine_job with capture 0 staged; returns 0 once the
 * engine reports READY (weights loaded and prewarmed). */
static int eng_start(void)
{
	models_scan();
	if (!nmodels)
		return -1;
	memset((void *)EXC, 0, sizeof(*EXC));
	EXC->in_gain_q16 = 65536;			/* model input: the AB13X level as captured (drive: GAIN) */
	EXC->out_gain_q16 = 32768;			/* model output x 0.5 (headroom; x4 again before the limiter) */
	eng_stage(0);
	ui.model_idx = 0;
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
	kprintf("%5lu ENGINE CPU%u: STATE %u ERR %u NAMB %u KIND %u (%u WEIGHTS), LOAD %lu US, %lu MS AFTER THE START; "
		"%u CAPTURES:", edge_ms(), ENG_CORE, EXC->state, EXC->err, EXC->namb_status, EXC->kind, EXC->weight_count,
		(unsigned long)((uint64_t)EXC->load_ticks * 1000000 / tick_hz()), ms_since(t), nmodels);
	for (unsigned i = 0; i < nmodels; i++)
		kprintf(" [%s %u]", (const char *)ui.model_name[i], ui.model_len[i]);
	kprintf("\n");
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
	trk_tail = A2->out_head;
	uint64_t t0 = ticks(), t_otg = t0, t_adsp = t0, t_sec = t0, t_st = t0, t_loop = t0, t_last_done = 0, t_first = 0;
	uint64_t t_ui = t0;
	ui_bypass = 0;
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
		if (ui.stop_req) {
			q->stopped = 1;
			break;
		}
		if ((int)ui.bypass != ui_bypass && parts[k].nam && eng_rc == 0) {	/* AMP / BYPASS tapped */
			ui_bypass = (int)ui.bypass;
			if (ui_bypass) {
				route_engine = 0;
			} else {
				eng_in_head = EXC->in_tail;
				EXC->in_head = eng_in_head;
				eng_out_tail = EXC->out_head;
				EXC->out_tail = eng_out_tail;
				dsb();
				route_engine = 1;
			}
			q->toggles++;
		}
		if (ms_since(t_ui) >= 20) {		/* levels for the UI core */
			t_ui = ticks();
			ui.in_pk = lv_in, ui.out_pk = lv_out, ui.limited = lv_lim, ui.gate_open = (uint32_t)gt.open;
			lv_in = lv_out = lv_lim = 0;
			ui.elapsed_ms = (uint32_t)ms_since(t0);
			ui.glitches = glitches;
			ui.dsp_lat_us = lat_last_us > 0 ? (uint32_t)lat_last_us : 0;
			ui.eng_load_pm = (uint32_t)((uint64_t)EXC->blk_last_ticks * 1000000 / tick_hz());
			ui.bt_state = bt_rc ? BTS_OFF : A2->state;
			ui.bt_rate = A2->dec_rate ? A2->dec_rate : A2->rate;
			ui.trk_pk = lv_trk > 32767 ? 32767 : lv_trk;
			ui.trk_drops = A2->trk_underruns;
			ui.bt_pc = A2->ctl_open;
			lv_trk = 0;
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
	q->why = why ? why : !pcm.done ? "TEARDOWN TIMEOUT" : q->stopped ? "STOP TAPPED" : "TIME";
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
	eng_rc = eng_start();
	kprintf("%5lu ENGINE: START %d\n", edge_ms(), eng_rc);
	/* touchscreen: clocks + I2C engine, L11C over RPMh, enable + reset, product id (touchdiag run 1) */
	struct touch_info ti;
	touch_rc = touch_prepare(&ti);
	if (!touch_rc)
		touch_rc = vrm_on("ldoc11", 3200, 7) ? -51 : touch_start(&ti);
	kprintf("%5lu TOUCH: RC %d STAGE %d, PRODUCT %c%c%c%c FW %02x.%02x.%02x.%02x\n", edge_ms(), touch_rc, ti.stage,
		ti.pid[0] ? ti.pid[0] : '-', ti.pid[1] ? ti.pid[1] : '-', ti.pid[2] ? ti.pid[2] : '-',
		ti.pid[3] ? ti.pid[3] : '-', ti.fw[0], ti.fw[1], ti.fw[2], ti.fw[3]);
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
	kprintf("%5lu >>> PHASE S: PLUG THE AB13X IN (GUITAR CONNECTED). WHEN THE AMP SCREEN APPEARS, PUT THE HEADPHONES "
		"ON CAREFULLY AND PLAY; TAP STOP WHEN DONE (WAITING UP TO 120 S)\n", edge_ms());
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
	uint32_t part_ms = touch_rc ? PT_NOTOUCH_MS : PT_PART_MS;
	fb_color(C_GREEN);
	kprintf("%5lu >>> PLAY! %s%s; %s\n", edge_ms(), parts[0].name,
		parts[0].nam && eng_rc ? " - ENGINE NOT LOADED, CLEAN SOUND" : "",
		touch_rc ? "NO TOUCH: STOPS AFTER 2 MIN" : "TAP STOP WHEN DONE");
	fb_color(C_WHITE);
	/* the UI core (cpu3) takes over the screen and the touchscreen */
	{	/* keep the capture table across the reset */
		static struct ui_shared keep;
		memcpy(&keep, (const void *)&ui, sizeof(ui));
		memset((void *)&ui, 0, sizeof(ui));
		memcpy((void *)ui.model_name, keep.model_name, sizeof(ui.model_name));
		memcpy((void *)ui.model_data, keep.model_data, sizeof(ui.model_data));
		memcpy((void *)ui.model_len, keep.model_len, sizeof(ui.model_len));
		ui.nmodels = keep.nmodels;
		ui.model_idx = keep.model_idx;
	}
	ui.eng_ok = eng_rc == 0;
	ui.touch_ok = touch_rc == 0;
	ui.gain_db = 0, ui.gate_db = UI_GATE_DEF, ui.vol_db = 0, ui.trk_db = UI_TRK_DEF;
	ui.run = 1;
	dsb();
	uint32_t udummy;
	ui_rc = probe_reads(UI_CORE, 0, 0, &udummy, 300) < 0 ? -1 : job_post(UI_CORE, ui_job, (void *)&ui) ? -2 : 0;
	if (!ui_rc)
		fb_mute(1);			/* console to the log only while the UI owns the screen */
	sec[0].fifo_min = 0xffff;
	for (unsigned k = 0; k < PT_PARTS && !fatal; k++) {
		if (k) {
			fb_color(C_GREEN);
			kprintf("%5lu >>> PART %u: %s\n", edge_ms(), k + 1, parts[k].name);
			fb_color(C_WHITE);
		}
		const char *w = stream_part(k, part_ms, &fatal);
		if (w) {
			why_end = w;
			break;
		}
	}
	apr_hook = 0;
	pt.t_end = ticks();
	ui.run = 0;				/* the UI finishes its pass and returns the screen */
	dsb();
	for (uint64_t tw = ticks(); !ui.exited && ui_rc == 0 && ms_since(tw) < 500;)
		;
	fb_mute(0);
	fb_clear(C_BLACK);
	pt_bt_stop();
	if (ps[0].stopped)
		why_end = "STOP TAPPED";
	if (fatal || (strcmp(why_end, "TIME") && strcmp(why_end, "STOP TAPPED")))
		rc = 8;
	fsr = out_fault();
host_off:
	xhci_stop();
	eng_stop();
vbus_off:
	otg_off(&og, why_end);
	otg_end(&og);
out_off:
	pt_bt_stop();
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
	kprintf("OTG: BEGIN %d (BOOST FSW %x -> 0B), VBUS ON %lu MS, OFF BECAUSE %s, RESTORED %s; %u POLLS, SLOWEST %u US, "
		"READ ERRORS %u\n", og.rc_begin, og.abl_fsw, og.t_on && og.t_off > og.t_on ? (unsigned long)((og.t_off - og.t_on) * 1000 / tick_hz()) : 0ul,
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
	kprintf("CAPTURES: %u IN THE PAYLOAD; ENGINE LOADS %u, LAST STATUS %u, KIND %u, LAST LOAD %lu US; UI LOADS %u\n",
		nmodels, EXC->loads, EXC->namb_status, EXC->kind,
		(unsigned long)((uint64_t)EXC->load_ticks * 1000000 / tick_hz()), ui.model_loads);
	kprintf("CONTROLS AT THE END: GAIN %d DB, GATE %d DB%s, VOL %d DB; GATE OPEN %u%% OF THE TIME\n", ui.gain_db,
		ui.gate_db, ui.gate_db == UI_GATE_OFF ? " (OFF)" : "", ui.vol_db,
		gt.samples ? (unsigned)((uint64_t)gt.open_samples * 100 / gt.samples) : 0);
	kprintf("UI: CORE %u RC %d, STARTED %u EXITED %u, %u FRAMES, %u TAPS; TOUCH RC %d; %u AMP/BYPASS TOGGLES; %u GLITCHES\n",
		UI_CORE, ui_rc, ui.started, ui.exited, ui.frames, ui.taps, touch_rc, ps[0].toggles, glitches);
	{
		const struct touch_stats *tsx = touch_stats();
		kprintf("TOUCH: %u FRAMES, %u ERRORS (%u NACK, %u TIMEOUT, %u CHECKSUM), %u ABORTS\n", tsx->frames,
			tsx->errors, tsx->nacks, tsx->timeouts, tsx->bad_sum, tsx->aborts);
	}
	if (bt_rc != -99) {
		const struct bthost_stats *h = bthost_stats();
		struct a2dp_ex *a = A2;
		kprintf("BLUETOOTH: RC %d, CORE %u JOB RC %d; %u CONNECTIONS, %u PAIRINGS (%u FAILED), %u AVDTP COMMANDS, "
			"%u STARTS, %u SUSPENDS; MEDIA %u PACKETS, %u LOST, %u BAD, %u NOT QUEUED\n", bt_rc, BT_CORE, btjob_rc,
			h->connections, h->pairings, h->pair_fail, h->avdtp_cmds, h->starts, h->suspends, h->media_pkts,
			h->media_lost, h->media_bad, a->pkt_dropped);
		kprintf("PC CONTROL: %u CHANNELS OPENED (%u REFUSED), %u MESSAGES IN, %u OUT; %u CAPTURES UPLOADED, %u UPLOADS "
			"FAILED\n", h->ctl_opens, h->ctl_refused, h->ctl_rx, h->ctl_tx, up.puts, up.fails);
		kprintf("TRACK: DECODED %u SBC FRAMES (%u ERRORS, %u PCM OVERRUNS) AT %u HZ, %u CH, SLOWEST PACKET %lu US; "
			"%u STARTS, %u UNDERRUNS, %u RESYNCS, %u FRAMES OUT (ENGINE CORE); SERVO %d..%d PPM (NOW %d); TRACK LEVEL "
			"%d DB\n", a->dec_frames, a->dec_errors, a->pcm_overrun, a->dec_rate, a->dec_channels,
			(unsigned long)((uint64_t)a->dec_max_ticks * 1000000 / tick_hz()), a->trk_starts, a->trk_underruns,
			a->trk_resyncs, a->trk_frames, a->trk_ppm_min, a->trk_ppm_max, a->trk_ppm, ui.trk_db);
	}
	kprintf("IRREGULAR SECONDS ONLY (PADDED/TRIMMED/LOST/SLOW LOOP); %u SECONDS IN TOTAL\n", nsec);
	kprintf("PER SECOND: S PART FIFO-MIN FIFO-MAX IN-PEAK PKTS WRITES DONE PAD TRIM MAX-DONE-GAP-MS BAD LOOP-MAX-MS "
		"OUT-PEAK\n");
	for (unsigned i = 0, shown = 0; i <= nsec && i < PT_SECS && shown < 60; i++) {
		if (!sec[i].pad && !sec[i].trim && !sec[i].bad && sec[i].loop_max_ms <= 4 && i + 1 < nsec)
			continue;
		shown++;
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
