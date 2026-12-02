/*
 * M5c passthrough (included by main.c in the `passthru` build): guitar -> AB13X (USB, phone is the host) -> FIFO
 * -> ASM stream -> CDC_DMA_RX_0 -> WCD9375 headphone output. No processing yet (clean guitar), a fixed digital
 * gain. The PC's USB log is gone while the phone is the USB host: everything is kept in the RAM log and goes out
 * once the PC is plugged back in.
 *
 * Clocks: the AB13X sends 48 samples per 1 ms frame from its own clock; the ADSP consumes 480-frame periods at the
 * codec clock. Between them a FIFO; no resampling yet. The FIFO level per second shows the drift; short reads are
 * padded (holding the last sample) and an overfull FIFO is trimmed, both counted.
 */
#include <string.h>
#include "../../platform/xhci.h"
#include "../../platform/otg.h"
#include "../../platform/spmi.h"

#define PT_MS		60000		/* passthrough time */
#define PT_VBUS_MAX	(PT_MS + 20000)	/* VBUS time limit (enumeration + passthrough + teardown) */
#define PT_DIGITAL_DB	(-10)		/* WCD RX digital volume (the tone used -20 dB with -26 dBFS samples) */
#define PT_INFLIGHT	3		/* 10 ms periods queued at the ADSP */
#define PT_PREFILL	960		/* FIFO samples before the first write */
#define PT_TRIM		2880		/* FIFO above this (60 ms) at a write: trimmed back to PT_PREFILL */
#define PT_SKIP_PKTS	200		/* first 200 ms of capture discarded (AB13X start-up transient) */
#define PT_FADE		9600		/* 200 ms fade-in of the output */
#define FIFO_N		16384u		/* power of two */
#define PT_SECS		(PT_MS / 1000 + 2)

void app_emergency(void) { otg_emergency(); }

static struct otg og;
static struct xhci_result xr;
static struct xhci_audio au;
static int16_t fifo[FIFO_N];
static uint32_t f_head, f_tail;		/* head: written, tail: read (free-running) */

static struct {
	uint32_t pkts, skipped, zero_len, cc_bad, overflow, samples_in;
	uint32_t writes, pad_samples, trimmed, out_samples;
	uint32_t done_gap_max_us, done_gap_min_us;
	uint64_t t_last_done;
	int started;
	uint64_t t_first_pkt, t_first_write, t_end;
} pt;

static struct pt_sec {
	uint16_t fifo_min, fifo_max, peak_in, done;
	uint16_t pkts, writes, pad, trim;
	uint16_t gap_max_ms;
} sec[PT_SECS];
static unsigned nsec;

static uint32_t fifo_level(void) { return f_head - f_tail; }

static void cap_packet(const uint8_t *p, unsigned len, unsigned cc)
{
	if (!p) {
		pt.cc_bad++;
		return;
	}
	if (cc != 1 && cc != 13)
		pt.cc_bad++;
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
		if (fifo_level() >= FIFO_N) {
			pt.overflow++;
			continue;
		}
		fifo[f_head++ & (FIFO_N - 1)] = v;
		pt.samples_in++;
	}
}

/* one 480-frame stereo period from the FIFO into a PCM slot */
static void fill_slot(unsigned slot)
{
	uint32_t lvl = fifo_level();
	if (lvl > PT_TRIM) {				/* too much buffered (latency): drop the oldest */
		pt.trimmed += lvl - PT_PREFILL;
		sec[nsec].trim += (uint16_t)(lvl - PT_PREFILL);
		f_tail += lvl - PT_PREFILL;
	}
	static int16_t last;
	uint8_t *q = pcm_mem + slot * SWEET_PCM_STRIDE;
	unsigned pad = 0;
	for (unsigned f = 0; f < SWEET_PCM_PERIOD / 4; f++) {
		int32_t v;
		if (f_tail != f_head)
			v = last = fifo[f_tail++ & (FIFO_N - 1)];
		else
			v = last, pad++;
		if (pt.out_samples < PT_FADE)
			v = v * (int32_t)pt.out_samples / PT_FADE;
		pt.out_samples++;
		uint16_t u = (uint16_t)(int16_t)v;
		q[f * 4 + 0] = q[f * 4 + 2] = (uint8_t)u;
		q[f * 4 + 1] = q[f * 4 + 3] = (uint8_t)(u >> 8);
	}
	pt.pad_samples += pad;
	sec[nsec].pad += (uint16_t)pad;
	pt.writes++;
	sec[nsec].writes++;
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
	int u = out_up(PT_DIGITAL_DB);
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
	say(C_YELLOW, "PHASE S: PLUG THE AB13X IN (GUITAR CONNECTED). WHEN THE SCREEN SAYS PLAY, PUT THE HEADPHONES ON CAREFULLY AND PLAY FOR 60 S (WAITING UP TO 120 S)");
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

	sweet_pcm_init(&pcm, PCM_IOVA | PCM_ALIAS, AFE_PORT_ID_RX_CODEC_DMA_RX_0, AFE_PORT_INDEX_RX_CODEC_DMA_RX_0);
	sweet_pcm_set_limit(&pcm, SWEET_PCM_STREAM_LIMIT);
	pcm.max_inflight = PT_INFLIGHT;
	pcm_active = 1;
	fb_color(C_GREEN);
	kprintf("%5lu >>> PLAY! PASSTHROUGH FOR 60 S (CLEAN GUITAR, NO EFFECTS)\n", edge_ms());
	fb_color(C_WHITE);

	uint64_t t0 = ticks(), t_otg = ticks(), t_adsp = ticks(), t_sec = ticks();
	sec[0].fifo_min = 0xffff;
	pt.done_gap_min_us = 0xffffffffu;
	unsigned done_seen = 0;
	while (ms_since(t0) < PT_MS) {
		xhci_audio_poll(cap_packet);
		edge_poll(0);
		if (pcm.completed != done_seen) {
			uint64_t now = ticks();
			if (pt.t_last_done && pcm.completed == done_seen + 1) {
				uint32_t us = (uint32_t)((now - pt.t_last_done) * 1000000 / tick_hz());
				if (us > pt.done_gap_max_us)
					pt.done_gap_max_us = us;
				if (us < pt.done_gap_min_us)
					pt.done_gap_min_us = us;
				if (us / 1000 > sec[nsec].gap_max_ms)
					sec[nsec].gap_max_ms = (uint16_t)(us / 1000);
			}
			sec[nsec].done += (uint16_t)(pcm.completed - done_seen);
			pt.t_last_done = now;
			done_seen = pcm.completed;
		}
		if (sweet_pcm_streaming(&pcm)) {
			int slot;
			while ((slot = sweet_pcm_free_slot(&pcm)) >= 0) {
				if (!pt.started) {
					if (fifo_level() < PT_PREFILL)
						break;
					pt.started = 1;
					pt.t_first_write = ticks();
				}
				fill_slot((unsigned)slot);
				if (pcm_send_one() <= 0)
					break;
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
			why_end = "PCM FAILED";
			break;
		}
		if (ms_since(t_otg) >= 20) {
			t_otg = ticks();
			if (otg_poll(&og, PT_VBUS_MAX) != OTG_ON) {
				why_end = og.why_off ? og.why_off : "VBUS OFF";
				break;
			}
		}
		if (ms_since(t_adsp) >= 100) {
			t_adsp = ticks();
			if (adsp_fatal()) {
				fatal = 1;
				why_end = "ADSP FATAL";
				break;
			}
		}
		if (ms_since(t_sec) >= 1000) {
			t_sec += tick_hz();
			fb_color(C_GREEN);
			kprintf("%5lu PT %2u S: FIFO %u..%u IN-PEAK %u WRITES %u DONE %u PAD %u TRIM %u\n", edge_ms(), nsec,
				sec[nsec].fifo_min, sec[nsec].fifo_max, sec[nsec].peak_in, sec[nsec].writes, sec[nsec].done,
				sec[nsec].pad, sec[nsec].trim);
			fb_color(C_WHITE);
			if (nsec % 10 == 9)
				rpc_line();
			if (nsec + 1 < PT_SECS) {
				nsec++;
				sec[nsec].fifo_min = 0xffff;
			}
		}
	}
	pt.t_end = ticks();
	if (pcm.failed || fatal || strcmp(why_end, "TIME"))
		rc = 8;

	/* drain the queued writes, then the ordered teardown (pause, close, ADM close, unmap) */
	sweet_pcm_stop(&pcm);
	t = ticks();
	while (!pcm.done && ms_since(t) < 3000) {
		xhci_audio_poll(cap_packet);
		edge_poll(1);
		pcm_pump();
	}
	pcm_active = 0;
	fsr = out_fault();
host_off:
	xhci_stop();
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
	kprintf("PCM: %s FAILED %u STATUS %x SENT %u COMPLETED %u STREAM %u COPP %u MAPPED %u; SMMU FSR %x\n",
		pcm.done ? "DONE" : "NOT DONE", pcm.failed, pcm.status, pcm.sent, pcm.completed, pcm.stream_open,
		pcm.copp_open, pcm.mapped, fsr);
	uint64_t run = pt.t_first_write && pt.t_end > pt.t_first_write ? pt.t_end - pt.t_first_write : 0;
	kprintf("OUT: %u WRITES (%u QUEUED AT MOST), %u SAMPLES, %u PADDED, %u TRIMMED; WRITE-DONE GAP %u..%u US; "
		"FIRST WRITE %lu MS AFTER THE FIRST PACKET; %lu MS STREAMED\n", pt.writes, PT_INFLIGHT, pt.out_samples,
		pt.pad_samples, pt.trimmed, pt.done_gap_min_us == 0xffffffffu ? 0 : pt.done_gap_min_us, pt.done_gap_max_us,
		pt.t_first_write ? (unsigned long)((pt.t_first_write - pt.t_first_pkt) * 1000 / tick_hz()) : 0ul,
		(unsigned long)(run * 1000 / tick_hz()));
	kprintf("PER SECOND: S FIFO-MIN FIFO-MAX IN-PEAK PKTS WRITES DONE PAD TRIM MAX-DONE-GAP-MS\n");
	for (unsigned i = 0; i <= nsec && i < PT_SECS; i++) {
		kprintf("P %2u %5u %5u %5u %4u %3u %3u %4u %4u %3u\n", i, sec[i].fifo_min == 0xffff ? 0 : sec[i].fifo_min,
			sec[i].fifo_max, sec[i].peak_in, sec[i].pkts, sec[i].writes, sec[i].done, sec[i].pad, sec[i].trim,
			sec[i].gap_max_ms);
		if ((i & 7) == 7)
			usbnet_flush(500);
	}
	usbnet_flush(2000);
	if (fatal)
		return 9;
	return rc;
}
