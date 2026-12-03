/*
 * SweetOne3K usbdiag (M5a), step 1: DRY RUN of the Type-C port role. READ-ONLY: no PMIC writes, no VBUS, no
 * change to the DWC3 role. It records what the PM6150 SMB5 charger/Type-C block reports while the user unplugs
 * the PC, (optionally) plugs the AB13X guitar plug in and out, and plugs the PC back in. The log stays in the RAM
 * ring and on screen while the PC is away and goes out over the USB log after the PC is back.
 *
 * Registers (PMIC SID 0; Xiaomi sweet smb5-reg.h, used as documentation): DCDC 0x1100, USBIN 0x1300, TYPEC 0x1500.
 * The AB13X step runs only if the hardware cannot switch VBUS on by itself: Linux (qpnp-smb5.c) clears
 * DCDC_OTG_CFG.OTG_EN_SRC_CFG ("configure VBUS for software control"), so a set bit could mean Type-C hardware
 * control of the OTG boost. If it is set and the port may act as a source, the step is skipped.
 */
#include <stdint.h>
#include "../../platform/sys.h"
#include "../../platform/fb.h"
#include "../../platform/spmi.h"
#include "../../platform/usbnet.h"
#ifdef USBDIAG_HOST
#include "../../platform/xhci.h"
#endif

#ifndef BUILD_ID
#define BUILD_ID "unknown"
#endif

#define DWC_DSTS		(0x0a600000UL + 0xc70c)

/* status registers watched for changes */
static const struct { uint16_t addr; const char *name; } st_regs[] = {
	{ 0x1310, "USBIN_RT" },		/* bit 4 plugin (VBUS present), 2 UV, 3 OV, 0 collapse */
	{ 0x1307, "APSD" },
	{ 0x1308, "APSD_RES" },
	{ 0x1110, "DCDC_RT" },
	{ 0x110b, "PATH" },
	{ 0x1140, "OTG_CMD" },		/* bit 0 OTG_EN */
	{ 0x1506, "SNK_STS" },		/* we are the sink: Rp seen */
	{ 0x1508, "SRC_STS" },		/* we are the source: Rd/Ra seen */
	{ 0x1509, "SM_STS" },		/* bit 5 attached */
	{ 0x150b, "MISC_STS" },		/* bit 0 CC attached, 1 orientation, 6 source mode, 4 VBUS error */
	{ 0x150d, "LEGACY" },
	{ 0x150f, "U_USB" },
	{ 0x1510, "TYPEC_RT" },
};
#define NST (sizeof(st_regs) / sizeof(st_regs[0]))

/* configuration registers, printed once */
static const struct { uint16_t addr; const char *name; } cfg_regs[] = {
	{ 0x1152, "OTG_ILIM_CFG" },
	{ 0x1153, "OTG_CFG" },		/* bit 1 OTG_EN_SRC_CFG */
	{ 0x1156, "OTG_FAULT_CFG" },
	{ 0x1358, "TYPE_C_CFG" },
	{ 0x1544, "MODE_CFG" },		/* bits 2:0 0 DRP, 1 disabled, 2 sink only, 4 source only; 3 try.src, 4 try.snk */
	{ 0x1546, "VCONN_CTL" },
	{ 0x1548, "CCOUT_CTL" },
	{ 0x1552, "CURRSRC_CFG" },
	{ 0x155e, "INT_EN_1" },
	{ 0x1560, "INT_EN_2" },
	{ 0x1570, "U_USB_CFG" },
};
#define NCFG (sizeof(cfg_regs) / sizeof(cfg_regs[0]))

static uint64_t t_boot;
static unsigned long now_ms(void) { return (unsigned long)ms_since(t_boot); }

static uint8_t cur[NST], prev[NST];

/* every change also goes into this table, printed again once the PC is back (the USB log can lose lines
 * around an unplug) */
#define NHIST 256
static struct { uint32_t ms; uint32_t dsts; uint8_t r[NST]; uint8_t phase; } hist[NHIST];
static unsigned nhist, hist_dropped;
static uint8_t phase = 'A';
static int have_prev, read_errors;
static uint32_t dsts_prev;

static int rd(unsigned addr, uint8_t *v)
{
	int r = spmi_read(0, addr, v);
	if (r) {
		read_errors++;
		*v = 0xee;
	}
	return r;
}

static int vbus(void) { return (cur[0] >> 4) & 1; }

static void decode(void)
{
	uint8_t misc = cur[9], mode_src = (misc >> 6) & 1;
	kprintf("         = VBUS %s, CC %s%s, ROLE %s, SNK %x SRC %x, OTG_EN %u\n", vbus() ? "PRESENT" : "ABSENT",
		misc & 1 ? "ATTACHED" : "OPEN", misc & 1 ? (misc & 2 ? " (CC2)" : " (CC1)") : "",
		misc & 1 ? (mode_src ? "SOURCE (DFP)" : "SINK (UFP)") : "-", cur[6], cur[7], cur[5] & 1);
}

static int quiet;	/* 1: record changes in the table only (no console output while VBUS is on) */

/* read all, print a line when anything changed; returns 1 on change */
static int sample(const char *why)
{
	for (unsigned i = 0; i < NST; i++)
		rd(st_regs[i].addr, &cur[i]);
	uint32_t dsts = rd32(DWC_DSTS);
	int changed = !have_prev;
	for (unsigned i = 0; i < NST && !changed; i++)
		changed = cur[i] != prev[i];
	if (((dsts >> 18) & 0xf) != ((dsts_prev >> 18) & 0xf))
		changed = 1;
	if (!changed)
		return 0;
	if (nhist < NHIST) {
		hist[nhist].ms = (uint32_t)now_ms();
		hist[nhist].dsts = dsts;
		hist[nhist].phase = phase;
		for (unsigned i = 0; i < NST; i++)
			hist[nhist].r[i] = cur[i];
		nhist++;
	} else {
		hist_dropped++;
	}
	if (quiet) {
		for (unsigned i = 0; i < NST; i++)
			prev[i] = cur[i];
		dsts_prev = dsts;
		have_prev = 1;
		return 1;
	}
	kprintf("%6lu %s:", now_ms(), why);
	for (unsigned i = 0; i < NST; i++)
		if (!have_prev || cur[i] != prev[i])
			kprintf(" %s %x", st_regs[i].name, cur[i]);
	kprintf(" | DSTS %x LINK %u\n", dsts, (dsts >> 18) & 0xf);
	decode();
	for (unsigned i = 0; i < NST; i++)
		prev[i] = cur[i];
	dsts_prev = dsts;
	have_prev = 1;
	return 1;
}

static void say(uint32_t color, const char *s)
{
	fb_color(color);
	kprintf("%6lu >>> %s\n", now_ms(), s);
	fb_color(C_WHITE);
}

/* poll for ms, stop early when done(); returns 1 if done() became true */
static int watch(unsigned ms, int (*done)(void))
{
	uint64_t t = ticks(), tp = 0;
	while (ms_since(t) < ms) {
		usbnet_poll();
		if (ms_since(tp) >= 10) {
			sample("CHANGE");
			tp = ticks();
			if (done && done())
				return 1;
		}
	}
	return 0;
}

static int vbus_gone(void) { return !vbus(); }

#ifdef USBDIAG_VBUS
/*
 * Step 2: source role + VBUS for the AB13X, no USB host yet. Writes ONLY 0x1152 (OTG current limit), 0x1153 (OTG
 * enable source), 0x1544 (Type-C power role) and 0x1140 (OTG enable); platform/spmi.c allows exactly these when
 * built with SPMI_ALLOW_OTG. VBUS is on only while a sink (Rd) is attached, at most VBUS_MAX_MS, and off at once
 * on detach or on any OTG fault bit (DCDC_RT bits 0-2: otg-fail, otg-oc-disable-sw, otg-oc-hiccup). ABL's values
 * are restored before the PC is asked back.
 */
#define R_OTG_CMD	0x1140
#define R_OTG_ILIM	0x1152
#define R_OTG_CFG	0x1153
#define R_MODE		0x1544
#ifdef USBDIAG_HOST
#define VBUS_MAX_MS	30000		/* enumeration + 15 s capture */
#else
#define VBUS_MAX_MS	20000
#endif
static uint8_t abl_ilim, abl_otgcfg, abl_mode;
static volatile int otg_touched;

void app_emergency(void)
{
	if (otg_touched) {
		spmi_write(0, R_OTG_CMD, 0);
		spmi_write(0, R_MODE, abl_mode);
	}
}

static int wr(unsigned addr, uint8_t v, const char *what)
{
	int r = spmi_write(0, addr, v);
	uint8_t back = 0xee;
	int rr = spmi_read(0, addr, &back);
	kprintf("%6lu WRITE %s %x <- %x: RC %d, READ BACK %x (RC %d)%s\n", now_ms(), what, addr, v, r, back, rr,
		r || rr || back != v ? " - MISMATCH" : "");
	return r || rr || back != v ? -1 : 0;
}

static int restore(void)
{
	int e = 0;
	e |= wr(R_OTG_CMD, 0, "OTG_CMD (OFF)");
	e |= wr(R_MODE, abl_mode, "MODE_CFG (ABL)");
	e |= wr(R_OTG_CFG, abl_otgcfg, "OTG_CFG (ABL)");
	e |= wr(R_OTG_ILIM, abl_ilim, "OTG_ILIM (ABL)");
	return e;
}

static struct {
	int configured, sink_seen, on, restored, aborted;
	uint32_t t_cfg, t_sink, t_on, t_off;
	const char *why_off;
	uint8_t src_at_on, misc_at_on, dcdc_at_off;
	uint32_t polls, max_poll_us;
} vb;

#ifdef USBDIAG_HOST
/* Step 3: with VBUS on, hand the DWC3 to xHCI, enumerate the AB13X (descriptors only), hand it back. */
static struct xhci_result xr;
static int host_done, host_rc, host_restart = -99;
static uint32_t host_t0, host_t1;
static uint64_t t_vbus_on;

static int host_ok(void)		/* called by the xHCI waits: VBUS may stay on? */
{
	uint8_t misc = 0, src = 0, dcdc = 0;
	rd(0x150b, &misc);
	rd(0x1508, &src);
	rd(0x1110, &dcdc);
	return (misc & 1) && (misc & 0x40) && (src & 0x0c) && !(dcdc & 7) && ms_since(t_vbus_on) < VBUS_MAX_MS;
}

/* ---- capture: 15 s from the AB13X's isoch IN endpoint, analysed per packet ---- */
#define CAP_MS		15000
#define NWIN		200			/* 100 ms windows */
static struct xhci_audio au;
static int au_rc = -99, au_found;
static uint32_t cap_t0, cap_t1;
static struct {
	uint32_t pkts, zero, cc[32], len_min, len_max, len_hist[4];	/* lengths: <96, 96, >96 (bytes), 0 */
	uint64_t samples, t_first, t_last, sq;
	int64_t sum;
	uint32_t peak;
	int aborted;
} cap;
static struct { uint16_t peak, rms; } win[NWIN];
static unsigned nwin;
static uint64_t win_t0, win_sq;
static uint32_t win_n, win_peak;

static uint32_t isqrt64(uint64_t v)
{
	uint64_t r = 0, b = 1ull << 62;
	while (b > v)
		b >>= 2;
	while (b) {
		if (v >= r + b) {
			v -= r + b;
			r = (r >> 1) + b;
		} else {
			r >>= 1;
		}
		b >>= 2;
	}
	return (uint32_t)r;
}

/* -dB below full scale (32768), 1 dB steps, 0..120 */
static unsigned dbfs(uint32_t x)
{
	uint64_t thr = 32768ull << 16;
	for (unsigned k = 0; k < 120; k++) {
		if (((uint64_t)x << 16) >= thr)
			return k;
		thr = thr * 58409 >> 16;		/* x 10^(-1/20) */
	}
	return 120;
}

static void win_close(void)
{
	if (nwin < NWIN && win_n) {
		win[nwin].peak = (uint16_t)win_peak;
		win[nwin].rms = (uint16_t)isqrt64(win_sq / win_n);
		nwin++;
	}
	win_sq = 0, win_n = 0, win_peak = 0;
}

/* The raw capture (mono S16LE), dumped over the USB log after the PC is back (tools/rawlog.py makes a WAV of it). */
#define REC_MAX		(48000u * 16u)
static int16_t rec[REC_MAX];
static uint32_t rec_n;

static void on_packet(const uint8_t *p, unsigned len, unsigned cc)
{
	cap.cc[cc < 32 ? cc : 31]++;
	if (!p)
		return;
	uint64_t now = ticks();
	cap.pkts++;
	if (!cap.t_first)
		cap.t_first = now, win_t0 = now;
	cap.t_last = now;
	if (!len)
		cap.zero++;
	if (cap.pkts == 1 || len < cap.len_min)
		cap.len_min = len;
	if (len > cap.len_max)
		cap.len_max = len;
	cap.len_hist[len == 0 ? 3 : len < 96 ? 0 : len == 96 ? 1 : 2]++;
	for (unsigned i = 0; i + 1 < len; i += 2) {
		int32_t v = (int16_t)(p[i] | p[i + 1] << 8);
		uint32_t a = (uint32_t)(v < 0 ? -v : v);
		cap.samples++;
		if (rec_n < REC_MAX)
			rec[rec_n++] = (int16_t)v;
		cap.sum += v;
		cap.sq += (uint64_t)((int64_t)v * v);
		if (a > cap.peak)
			cap.peak = a;
		if (a > win_peak)
			win_peak = a;
		win_sq += (uint64_t)((int64_t)v * v);
		win_n++;
	}
	if (now - win_t0 >= tick_hz() / 10) {
		win_close();
		win_t0 = now;
	}
}

/* the AS interface with an isoch IN endpoint (alt > 0), from the configuration descriptor */
static int find_capture(struct xhci_audio *a)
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

static uint64_t mf_total, mf_t0, mf_t1;

#ifdef SPMI_ALLOW_FSW
/* Noise test (2026-12-03): the boost's switching frequency (SMB5 DCDC_FSW_SEL 0x1150) stepped every 3 s through
 * the values Linux's smb5-lib.c uses (raw 11 = its OTG setting "800 kHz"), the bootloader's value first and last */
#define FSW_REG		0x1150
#define FSW_SEG_MS	3000
static const uint8_t fsw_vals[4] = { 0x0b, 0x07, 0x0f, 0x08 };
static uint8_t fsw_abl, fsw_now, sdcdc5, otg_ilim_now;
static int fsw_rd_rc = -99, fsw_wr_fail;
static struct { uint8_t val, back; uint32_t pkt, ms; } fsw_seg[6];
static unsigned fsw_nseg;
static void fsw_set(uint8_t v, uint32_t ms)
{
	uint8_t back = 0xff;
	if (spmi_write(0, FSW_REG, v) || spmi_read(0, FSW_REG, &back) || back != v)
		fsw_wr_fail++;
	if (fsw_nseg < 6) {
		fsw_seg[fsw_nseg].val = v, fsw_seg[fsw_nseg].back = back;
		fsw_seg[fsw_nseg].pkt = cap.pkts, fsw_seg[fsw_nseg].ms = ms;
		fsw_nseg++;
	}
	fsw_now = v;
}
#endif

static void capture(void)
{
	au_found = find_capture(&au);
	if (!au_found)
		return;
	cap_t0 = (uint32_t)now_ms();
	au_rc = xhci_audio_start(&au);
	if (!au_rc) {
		uint64_t t = ticks(), tc = ticks();
		uint32_t mf_last = xhci_mfindex();
		mf_t0 = t;
#ifdef SPMI_ALLOW_FSW
		fsw_rd_rc = spmi_read(0, FSW_REG, &fsw_abl) | spmi_read(0, 0x11c4, &sdcdc5) | spmi_read(0, 0x1152, &otg_ilim_now);
		fsw_now = fsw_abl;
		fsw_seg[0].val = fsw_seg[0].back = fsw_abl, fsw_seg[0].pkt = 0, fsw_seg[0].ms = 0, fsw_nseg = 1;
		unsigned fsw_k = 0;
#endif
		while (ms_since(t) < CAP_MS) {
			xhci_audio_poll(on_packet);
#ifdef SPMI_ALLOW_FSW
			if (!fsw_rd_rc && fsw_k < 4 && ms_since(t) >= (fsw_k + 1) * FSW_SEG_MS) {
				fsw_set(fsw_vals[fsw_k], (uint32_t)ms_since(t));
				fsw_k++;
			}
#endif
			uint32_t mf = xhci_mfindex();
			mf_total += (mf - mf_last) & 0x3fff;
			mf_last = mf;
			if (ms_since(tc) >= 5) {
				tc = ticks();
				if (!host_ok()) {
					cap.aborted = 1;
					break;
				}
			}
		}
		mf_t1 = ticks();
#ifdef SPMI_ALLOW_FSW
		if (!fsw_rd_rc && fsw_now != fsw_abl)
			fsw_set(fsw_abl, (uint32_t)ms_since(t));	/* restore the bootloader's value */
#endif
		win_close();
	}
	cap_t1 = (uint32_t)now_ms();
}

static void print_capture(void)
{
	kprintf("CAPTURE: FOUND %d IFACE %u ALT %u EP %02x MPS %u INTERVAL %u; START RC %d (SETCFG %u CFGEP %u SETIF %u "
		"SETCUR %u GETCUR %u RATE READ %u); FU5 MUTE %u (CC %u) VOLUME %d/256 DB (CC %u)\n", au_found, au.iface, au.alt,
		au.ep, au.mps, au.interval, au_rc, au.cc_setcfg, au.cc_cfgep, au.cc_setif, au.cc_setcur, au.cc_getcur,
		au.rate_read, au.mute, au.cc_mute, au.vol, au.cc_vol);
	if (au_rc)
		return;
	uint64_t dt = cap.t_last - cap.t_first;
	uint64_t rate_mhz = dt ? (cap.samples - cap.samples / (cap.pkts ? cap.pkts : 1)) * tick_hz() * 1000 / dt : 0;
	kprintf("CAPTURE: %u MS, %u PACKETS (%u EMPTY), %lu SAMPLES; LENGTHS %u..%u (<96: %u, 96: %u, >96: %u); %s\n",
		cap_t1 - cap_t0, cap.pkts, cap.zero, (unsigned long)cap.samples, cap.len_min, cap.len_max, cap.len_hist[0],
		cap.len_hist[1], cap.len_hist[2], cap.aborted ? "ABORTED (PORT/VBUS CHECK)" : "RAN TO THE END");
	kprintf("CAPTURE: MEASURED RATE %lu.%03lu HZ (AGAINST CNTVCT); COMPLETION CODES:", (unsigned long)(rate_mhz / 1000),
		(unsigned long)(rate_mhz % 1000));
	for (unsigned i = 0; i < 32; i++)
		if (cap.cc[i])
			kprintf(" %u x%u", i, cap.cc[i]);
	kprintf("\n");
	uint32_t rms = cap.samples ? isqrt64(cap.sq / cap.samples) : 0;
	int32_t dc = cap.samples ? (int32_t)(cap.sum / (int64_t)cap.samples) : 0;
	unsigned resyncs = 0, missed = 0;
	xhci_audio_stats(&resyncs, &missed);
	uint32_t pps10 = dt ? (uint32_t)((uint64_t)(cap.pkts - 1) * tick_hz() * 10 / dt) : 0;
	kprintf("CAPTURE: %u.%u PACKETS/S (EXPECTED 1000), SCHEDULE RESTARTS %u, MISSED-SERVICE TDS %u\n", pps10 / 10,
		pps10 % 10, resyncs, missed);
	kprintf("CAPTURE: MFINDEX %lu MICROFRAMES/S (EXPECTED 8000)\n",
		(unsigned long)(mf_t1 > mf_t0 ? mf_total * tick_hz() / (mf_t1 - mf_t0) : 0));
	kprintf("CAPTURE: PEAK %u (-%u DBFS), RMS %u (-%u DBFS), DC %d\n", cap.peak, dbfs(cap.peak), rms, dbfs(rms), dc);
#ifdef SPMI_ALLOW_FSW
	kprintf("FSW TEST: READ RC %d; BOOTLOADER DCDC_FSW_SEL %x, ENG_SDCDC_CFG5 %x, OTG ILIM %x; %u WRITE FAILURES\n",
		fsw_rd_rc, fsw_abl, sdcdc5, otg_ilim_now, fsw_wr_fail);
	for (unsigned i = 0; i < fsw_nseg; i++)
		kprintf("FSW SEGMENT %u: VALUE %x (READ BACK %x) FROM %u MS, PACKET %u\n", i, fsw_seg[i].val, fsw_seg[i].back,
			fsw_seg[i].ms, fsw_seg[i].pkt);
#endif
	kprintf("LEVELS PER 100 MS (PEAK/RMS IN -DBFS), %u WINDOWS:\n", nwin);
	for (unsigned i = 0; i < nwin; i += 10) {
		kprintf("L %5u MS:", i * 100);
		for (unsigned j = i; j < nwin && j < i + 10; j++)
			kprintf(" %3u/%3u", dbfs(win[j].peak), dbfs(win[j].rms));
		kprintf("\n");
		usbnet_flush(200);
	}
}

static unsigned b64(char *o, const uint8_t *p, unsigned n)
{
	static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	unsigned k = 0;
	for (unsigned i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
		o[k++] = t[v >> 18 & 63], o[k++] = t[v >> 12 & 63];
		o[k++] = i + 1 < n ? t[v >> 6 & 63] : '=';
		o[k++] = i + 2 < n ? t[v & 63] : '=';
	}
	return k;
}

/* "R <sample offset> <base64 of 384 samples>" lines into the log ring only (not the screen), paced by the USB link. */
static void dump_raw(void)
{
	if (!rec_n || !usbnet_ready())
		return;
	kprintf("RAW BEGIN %u SAMPLES, 48000 HZ, MONO S16LE (LOG ONLY)\n", rec_n);
	usbnet_flush(1000);
	static char line[32 + 1024 + 2];
	uint32_t sum = 0, lines = 0;
	for (uint32_t i = 0; i < rec_n; i += 384) {
		unsigned n = rec_n - i < 384 ? rec_n - i : 384;
		unsigned k = 0;
		line[k++] = 'R', line[k++] = ' ';
		for (int sh = 20; sh >= 0; sh -= 4)
			line[k++] = "0123456789abcdef"[(i >> sh) & 15];
		line[k++] = ' ';
		k += b64(line + k, (const uint8_t *)(rec + i), n * 2);
		line[k++] = '\n';
		log_write(line, k);
		for (unsigned j = 0; j < n; j++)
			sum += (uint16_t)rec[i + j];
		if ((++lines & 15) == 0) {
			usbnet_flush(3000);
			if (!usbnet_ready()) {
				kprintf("RAW ABORTED AT %u (USB LOG GONE)\n", i);
				return;
			}
		}
	}
	usbnet_flush(3000);
	kprintf("RAW END %u SAMPLES, %u LINES, SUM %x\n", rec_n, lines, sum);
}

static void hexdump(const char *tag, const uint8_t *p, unsigned n)
{
	for (unsigned o = 0; o < n; o += 32) {
		kprintf("%s %03x:", tag, o);
		for (unsigned i = o; i < n && i < o + 32; i++)
			kprintf(" %02x", p[i]);
		kprintf("\n");
		usbnet_flush(200);
	}
}

static void print_host(void)
{
	kprintf("HOST: RC %d STAGE %d ERR %d IN %u MS; DWC3 GSNPSID %x GCTL BEFORE %x; RESTART DEVICE MODE %d\n", host_rc,
		xr.stage, xr.err, host_t1 - host_t0, xr.gsnpsid, xr.gctl_before, host_restart);
	kprintf("XHCI %x: HCS1 %x HCS2 %x HCC1 %x PAGESIZE %x SCRATCH %u; USB2 PORTS %u+%u, USB3 PORTS %u+%u\n",
		xr.hciversion, xr.hcs1, xr.hcs2, xr.hcc1, xr.pagesize, xr.nscratch, xr.usb2_port, xr.usb2_count,
		xr.usb3_port, xr.usb3_count);
	kprintf("PORTSC: AFTER RUN %x, CONNECT %x AFTER %u MS, AFTER RESET %x (%u MS); SPEED %d (%s)\n", xr.portsc_run,
		xr.portsc_conn, xr.connect_ms, xr.portsc_reset, xr.reset_ms, xr.speed,
		xr.speed == 1 ? "FULL" : xr.speed == 2 ? "LOW" : xr.speed == 3 ? "HIGH" : xr.speed == 4 ? "SUPER" : "-");
	kprintf("SLOT %d; CC ENABLE %u ADDRESS %u EVAL %u; DEV8 %u DEV18 %u CFG9 %u CFG %u\n", xr.slot, xr.cc_enable,
		xr.cc_address, xr.cc_eval, xr.cc_dev8, xr.cc_dev18, xr.cc_cfg9, xr.cc_cfg);
	kprintf("FRAME CLOCK: MOCK UTMI CFG %x -> %x (RC %d); GUCTL %08x GFLADJ %08x\n", xr.utmi_cfg_found, xr.utmi_cfg_set,
		xr.utmi_rc, xr.guctl, xr.gfladj);
	kprintf("EP0 HALTS RECOVERED %u (LAST CC %u; RESET EP CC %u, SET DEQ CC %u)\n", xr.ep0_errors, xr.ep0_last_cc,
		xr.cc_reset_ep, xr.cc_set_deq);
	if (xr.stage < 9)
		return;
	const uint8_t *d = xr.dev;
	kprintf("DEVICE: USB %x.%02x CLASS %x/%x/%x EP0 %u, VID:PID %04x:%04x REL %x, CONFIGS %u\n", d[3], d[2], d[4], d[5],
		d[6], d[7], d[8] | d[9] << 8, d[10] | d[11] << 8, d[12] | d[13] << 8, d[17]);
	hexdump("DEV", d, 18);
	if (!xr.cfg_len)
		return;
	hexdump("CFG", xr.cfg, xr.cfg_len);
	unsigned cur_class = 0, cur_sub = 0;
	for (unsigned o = 0; o + 2 <= xr.cfg_len && xr.cfg[o] >= 2; o += xr.cfg[o]) {
		const uint8_t *q = xr.cfg + o;
		unsigned len = q[0], type = q[1];
		if (o + len > xr.cfg_len)
			break;
		if (type == 2 && len >= 9)
			kprintf("  CONFIG %u: %u INTERFACES, ATTR %x, MAXPOWER %u MA\n", q[5], q[4], q[7], q[8] * 2u);
		else if (type == 4 && len >= 9) {
			cur_class = q[5], cur_sub = q[6];
			kprintf("  INTERFACE %u ALT %u: CLASS %x/%x/%x, %u ENDPOINTS\n", q[2], q[3], q[5], q[6], q[7], q[4]);
		} else if (type == 5 && len >= 7)
			kprintf("    ENDPOINT %02x: ATTR %x (%s), MAXPACKET %u, INTERVAL %u\n", q[2], q[3],
				(q[3] & 3) == 1 ? "ISOCH" : (q[3] & 3) == 2 ? "BULK" : (q[3] & 3) == 3 ? "INTERRUPT" : "CONTROL",
				q[4] | q[5] << 8, q[6]);
		else if (type == 0x24 && cur_class == 1 && cur_sub == 2 && len >= 8 && q[2] == 2) {
			kprintf("    FORMAT TYPE %u: %u CHANNELS, %u BYTES/SUBFRAME, %u BITS, RATES:", q[3], q[4], q[5], q[6]);
			unsigned n = q[7];
			for (unsigned i = 0; i < n && 8 + 3 * i + 2 < len; i++)
				kprintf(" %u", q[8 + 3 * i] | q[9 + 3 * i] << 8 | (unsigned)q[10 + 3 * i] << 16);
			kprintf("%s\n", n ? "" : " CONTINUOUS");
		} else if (type == 0x24 && cur_class == 1 && cur_sub == 1 && len >= 3)
			kprintf("    AC SUBTYPE %u (ID %u)\n", q[2], len >= 4 ? q[3] : 0);
		else if (type == 0x24 && cur_class == 1 && cur_sub == 2 && len >= 3 && q[2] == 1 && len >= 7)
			kprintf("    AS GENERAL: TERMINAL %u, FORMAT TAG %x\n", q[3], q[5] | q[6] << 8);
		usbnet_flush(100);
	}
}
#endif

static void vbus_step(uint8_t ilim, uint8_t otgcfg, uint8_t mode)
{
	abl_ilim = ilim, abl_otgcfg = otgcfg, abl_mode = mode;
	uint8_t usbin = 0, misc = 0;
	rd(0x1310, &usbin);
	rd(0x150b, &misc);
	if ((usbin & 0x10) || (misc & 1)) {
		say(C_RED, "PORT NOT OPEN (VBUS OR CC STILL PRESENT): VBUS STEP NOT STARTED");
		vb.aborted = 1;
		return;
	}
	otg_touched = 1;
	int e = 0;
	e |= wr(R_OTG_CMD, 0, "OTG_CMD (OFF)");
	e |= wr(R_OTG_ILIM, 0x00, "OTG_ILIM (500 MA)");
	e |= wr(R_OTG_CFG, otgcfg & ~2u, "OTG_CFG (SOFTWARE ENABLE)");
	e |= wr(R_MODE, (uint8_t)((mode & ~7u) | 4u), "MODE_CFG (SOURCE ONLY)");
	vb.t_cfg = (uint32_t)now_ms();
	if (e) {
		say(C_RED, "A WRITE FAILED: RESTORING, VBUS STEP NOT STARTED");
		vb.aborted = 1;
		vb.restored = !restore();
		return;
	}
	vb.configured = 1;
	phase = 'S';
#ifdef USBDIAG_HOST
	say(C_YELLOW, "PHASE S: PLUG THE AB13X (GUITAR CONNECTED) IN NOW. PLAY FOR ABOUT 10 S, THEN MUTE THE STRINGS AND WAIT UNTIL THIS SCREEN SAYS TO UNPLUG IT (WAITING UP TO 120 S)");
#else
	say(C_YELLOW, "PHASE S: PLUG THE AB13X IN NOW AND LEAVE IT IN UNTIL THIS SCREEN SAYS TO UNPLUG IT (VBUS ON FOR 20 S ONCE DETECTED; WAITING UP TO 120 S)");
#endif
	quiet = 1;
	uint64_t t0 = ticks(), tp = 0, t_on = 0;
	for (;;) {
		uint64_t tl = ticks();
		uint8_t src = 0, dcdc = 0;
		rd(0x150b, &misc);
		rd(0x1508, &src);
		rd(0x1110, &dcdc);
		if (!vb.on)
			rd(0x1310, &usbin);
		int sink = (misc & 1) && (misc & 0x40) && (src & 0x0c);	/* attached, we are source, Rd seen */
		if (vb.on) {
#ifdef USBDIAG_HOST
			if (!host_done && sink && !(dcdc & 7) && ms_since(t_on) >= 300) {	/* VBUS settled, device powered */
				t_vbus_on = t_on;
				host_t0 = (uint32_t)now_ms();
				usbnet_stop();
				host_rc = xhci_probe(&xr, host_ok);
				if (!host_rc)
					capture();
				xhci_stop();
				host_t1 = (uint32_t)now_ms();
				host_done = 1;
				continue;		/* re-read the port before deciding */
			}
			const char *why = !sink ? "SINK DETACHED" : (dcdc & 7) ? "OTG FAULT BIT" :
				host_done ? "HOST STEP DONE" : ms_since(t_on) >= VBUS_MAX_MS ? "TIME LIMIT" : 0;
#else
			const char *why = !sink ? "SINK DETACHED" : (dcdc & 7) ? "OTG FAULT BIT" :
				ms_since(t_on) >= VBUS_MAX_MS ? "TIME LIMIT" : 0;
#endif
			if (why) {
				spmi_write(0, R_OTG_CMD, 0);
				vb.on = 0;
				vb.t_off = (uint32_t)now_ms();
				vb.why_off = why;
				vb.dcdc_at_off = dcdc;
				phase = 'f';
				sample("OFF");
				break;
			}
		} else {
			if (usbin & 0x10) {		/* VBUS from outside (PC plugged in?) with ours off: stop */
				vb.why_off = "VBUS FROM OUTSIDE BEFORE ANY SINK";
				break;
			}
			if (sink) {
				vb.sink_seen = 1;
				vb.t_sink = (uint32_t)now_ms();
				vb.src_at_on = src, vb.misc_at_on = misc;
				spmi_write(0, R_OTG_CMD, 1);
				vb.on = 1;
				t_on = ticks();
				vb.t_on = (uint32_t)now_ms();
				phase = 'V';
			} else if (ms_since(t0) >= 120000) {
				vb.why_off = "NO SINK IN 120 S";
				break;
			}
		}
		if (ms_since(tp) >= 10) {
			sample("S");
			tp = ticks();
		}
		vb.polls++;
		uint32_t us = (uint32_t)((ticks() - tl) * 1000000 / tick_hz());
		if (us > vb.max_poll_us)
			vb.max_poll_us = us;
	}
	quiet = 0;
	vb.restored = !restore();
	otg_touched = 0;
#ifdef USBDIAG_HOST
	if (host_done)
		host_restart = usbnet_restart();
#endif
	kprintf("VBUS STEP: SINK %s AT %u MS (SRC_STS %x MISC %x), VBUS ON %u -> OFF %u MS (%u MS), OFF BECAUSE: %s; "
		"DCDC_RT AT OFF %x; %u POLLS, SLOWEST %u US; REGISTERS RESTORED: %s\n",
		vb.sink_seen ? "SEEN" : "NOT SEEN", vb.t_sink, vb.src_at_on, vb.misc_at_on, vb.t_on, vb.t_off,
		vb.t_off > vb.t_on ? vb.t_off - vb.t_on : 0, vb.why_off ? vb.why_off : "?", vb.dcdc_at_off, vb.polls,
		vb.max_poll_us, vb.restored ? "YES" : "NO - CHECK");
	phase = 'c';
	say(C_YELLOW, "VBUS IS OFF, ROLE BACK TO SINK ONLY. UNPLUG THE AB13X NOW (WATCHING 15 S)");
	watch(15000, 0);
}
#endif
static int pc_back(void) { return vbus() && usbnet_ready(); }

void main(uint64_t dtb)
{
	(void)dtb;
	t_boot = ticks();
	fb_clear(C_BLACK);
	fb_color(C_GREEN);
#if defined(USBDIAG_HOST)
	fb_puts("SWEETONE3K USBDIAG (M5A) STEP 3: VBUS + XHCI HOST, ENUMERATE THE AB13X\n");
#elif defined(USBDIAG_VBUS)
	fb_puts("SWEETONE3K USBDIAG (M5A) STEP 2: SOURCE ROLE + VBUS FOR THE AB13X (NO USB HOST)\n");
#else
	fb_puts("SWEETONE3K USBDIAG (M5A) DRY RUN: TYPE-C STATUS, READ-ONLY\n");
#endif
	fb_color(C_WHITE);
	kprintf("BUILD %s\n", BUILD_ID);

	int us = usbnet_start();
	uint64_t tu = ticks();
	while (us == 0 && !usbnet_ready() && ms_since(tu) < 15000)
		usbnet_poll();
	kprintf("USB LOG: START %d, %s AFTER %lu MS\n", us, usbnet_ready() ? "PC CONNECTED" : "NO PC", ms_since(tu));

	int si = spmi_init();
	kprintf("SPMI: INIT %d\n", si);
	if (si) {
		fb_color(C_RED);
		kprintf("RESULT: SPMI NOT AVAILABLE, NOTHING READ\n");
		usbnet_flush(2000);
		halt_for_fastboot();
	}

	uint8_t cfg[NCFG];
	kprintf("CONFIG:");
	for (unsigned i = 0; i < NCFG; i++) {
		rd(cfg_regs[i].addr, &cfg[i]);
		kprintf(" %s %x", cfg_regs[i].name, cfg[i]);
	}
	kprintf("\n");
	uint8_t otg_cfg = cfg[1], mode = cfg[4];
	unsigned role = mode & 7;
	const char *role_s = role == 0 ? "DRP (TOGGLES)" : role == 2 ? "SINK ONLY" : role == 4 ? "SOURCE ONLY" :
		(role & 1) ? "TYPE-C DISABLED" : "?";
	int hw_vbus = (otg_cfg >> 1) & 1;
	int may_source = role == 0 || role == 4;
	kprintf("PORT ROLE CONFIG: %s%s%s; OTG ENABLE SOURCE: %s\n", role_s, mode & 8 ? ", TRY.SRC" : "",
		mode & 16 ? ", TRY.SNK" : "", hw_vbus ? "HARDWARE (OTG_EN_SRC_CFG = 1)" : "SOFTWARE (OTG_EN_SRC_CFG = 0)");
	int ab13x_ok = !(hw_vbus && may_source);
	kprintf("AB13X STEP: %s\n", ab13x_ok ? "YES (VBUS CANNOT COME ON WITHOUT A SOFTWARE WRITE, AS FAR AS WE KNOW)" :
		"SKIPPED (THE HARDWARE MIGHT SWITCH VBUS ON BY ITSELF)");

	phase = 'A';
	say(C_GREEN, "PHASE A: BASELINE WITH THE PC CONNECTED (5 S)");
	sample("BASELINE");
	watch(5000, 0);
	usbnet_flush(1000);

	phase = 'B';
	say(C_YELLOW, "PHASE B: UNPLUG THE PC CABLE FROM THE PHONE NOW (WAITING UP TO 300 S)");
	int gone = watch(300000, vbus_gone);
	if (!gone) {
		say(C_RED, "VBUS NEVER WENT AWAY: PHASE B TIMED OUT");
	} else {
		phase = 'O';
		say(C_GREEN, "VBUS GONE: PC UNPLUGGED. WATCHING THE OPEN PORT FOR 10 S");
		watch(10000, 0);
#ifdef USBDIAG_VBUS
		(void)ab13x_ok;
		vbus_step(cfg[0], cfg[1], cfg[4]);
#else
		if (ab13x_ok) {
			phase = 'C';
			say(C_YELLOW, "PHASE C: PLUG THE AB13X (GUITAR PLUG) INTO THE PHONE NOW. WATCHING 20 S");
			watch(20000, 0);
			phase = 'c';
			say(C_YELLOW, "PHASE C: UNPLUG THE AB13X AGAIN. WATCHING 15 S");
			watch(15000, 0);
		} else {
			say(C_GREY, "PHASE C SKIPPED (SEE AB13X STEP ABOVE). DO NOT PLUG THE AB13X IN");
		}
#endif
	}
	phase = 'D';
	say(C_YELLOW, "PHASE D: PLUG THE PC CABLE BACK IN (WAITING UP TO 180 S)");
	int back = watch(180000, pc_back);
	say(back ? C_GREEN : C_RED, back ? "PC BACK, USB LOG CONNECTED" : "PC NOT BACK IN 180 S");
	watch(2000, 0);

	usbnet_flush(3000);
	kprintf("HISTORY (%u CHANGES, %u NOT KEPT); PHASES A BASELINE, B WAIT UNPLUG, O OPEN, C AB13X IN, c AB13X OUT, "
		"S SOURCE ROLE WAITING FOR A SINK, V VBUS ON, f VBUS JUST OFF, D WAIT PC\n       MS P", nhist, hist_dropped);
	for (unsigned i = 0; i < NST; i++)
		kprintf(" %s", st_regs[i].name);
	kprintf(" DSTS\n");
	for (unsigned k = 0; k < nhist; k++) {
		kprintf("H %6u %c", hist[k].ms, hist[k].phase);
		for (unsigned i = 0; i < NST; i++)
			kprintf(" %02x", hist[k].r[i]);
		kprintf(" %x\n", hist[k].dsts);
		if ((k & 15) == 15)
			usbnet_flush(500);
	}
	usbnet_flush(3000);
	const struct usbnet_stats *s = usbnet_stats();
	kprintf("USB LOG: RESETS %u CONNECTS %u RX %u TX %u ERRORS %u; SPMI READ ERRORS %d\n", s->resets, s->connects,
		s->rx_frames, s->tx_frames, s->errors, read_errors);
#ifdef USBDIAG_VBUS
#ifdef USBDIAG_HOST
	print_host();
	print_capture();
	dump_raw();
	int ok = !au_rc && !cap.aborted && cap.pkts > CAP_MS * 9 / 10 && cap.pkts < CAP_MS * 11 / 10 && gone && back && !read_errors && vb.configured && vb.sink_seen && vb.restored && host_done && !host_rc;
#else
	int ok = gone && back && !read_errors && vb.configured && vb.sink_seen && vb.restored && vb.why_off &&
		vb.why_off[0] == 'T';
#endif
	fb_color(ok ? C_GREEN : C_RED);
	if (!vb.configured && !vb.aborted)
		kprintf("RESULT: VBUS STEP NOT RUN (THE PC WAS NOT UNPLUGGED); NOTHING WRITTEN\n");
	else
		kprintf("RESULT: VBUS STEP %s: SINK %s, VBUS ON %u MS, OFF BECAUSE %s, ABL VALUES RESTORED %s\n",
			ok ? "OK" : "NOT OK", vb.sink_seen ? "DETECTED" : "NOT DETECTED",
			vb.t_off > vb.t_on ? vb.t_off - vb.t_on : 0, vb.why_off ? vb.why_off : "-", vb.restored ? "YES" : "NO");
#else
	fb_color(gone && back && !read_errors ? C_GREEN : C_RED);
	kprintf("RESULT: DRY RUN %s: UNPLUG %s, REPLUG %s, AB13X STEP %s, NOTHING WRITTEN\n",
		gone && back ? "COMPLETE" : "INCOMPLETE", gone ? "SEEN" : "NOT SEEN", back ? "SEEN" : "NOT SEEN",
		ab13x_ok ? "RUN" : "SKIPPED");
#endif
	usbnet_flush(3000);
	halt_for_fastboot();
}

/* No secondary cores in this target. */
void secondary_main(uint64_t idx)
{
	(void)idx;
	for (;;)
		__asm__ volatile("wfe");
}
