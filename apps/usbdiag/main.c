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
static int pc_back(void) { return vbus() && usbnet_ready(); }

void main(uint64_t dtb)
{
	(void)dtb;
	t_boot = ticks();
	fb_clear(C_BLACK);
	fb_color(C_GREEN);
	fb_puts("SWEETONE3K USBDIAG (M5A) DRY RUN: TYPE-C STATUS, READ-ONLY\n");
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
	}
	phase = 'D';
	say(C_YELLOW, "PHASE D: PLUG THE PC CABLE BACK IN (WAITING UP TO 180 S)");
	int back = watch(180000, pc_back);
	say(back ? C_GREEN : C_RED, back ? "PC BACK, USB LOG CONNECTED" : "PC NOT BACK IN 180 S");
	watch(2000, 0);

	usbnet_flush(3000);
	kprintf("HISTORY (%u CHANGES, %u NOT KEPT); PHASES A BASELINE, B WAIT UNPLUG, O OPEN, C AB13X IN, c AB13X OUT, "
		"D WAIT PC\n       MS P", nhist, hist_dropped);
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
	fb_color(gone && back && !read_errors ? C_GREEN : C_RED);
	kprintf("RESULT: DRY RUN %s: UNPLUG %s, REPLUG %s, AB13X STEP %s, NOTHING WRITTEN\n",
		gone && back ? "COMPLETE" : "INCOMPLETE", gone ? "SEEN" : "NOT SEEN", back ? "SEEN" : "NOT SEEN",
		ab13x_ok ? "RUN" : "SKIPPED");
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
