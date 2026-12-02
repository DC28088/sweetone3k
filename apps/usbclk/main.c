/*
 * SweetOne3K usbclk (M5a): frame-clock test of the DWC3 xHCI host, hands-free (the PC stays plugged in).
 *
 * usbhost runs 2 and 4 saw the host send 3125 isochronous INs per second to a full-speed endpoint with a 1 ms
 * interval, with SIA and with explicit Frame IDs alike: the controller's (micro)frames are 3.125x too short, which is
 * 60 MHz / 19.2 MHz. This stops the USB log, brings the controller up as a host WITHOUT port power (no VBUS: the PMIC
 * is not touched; the PC only sees a short disconnect), measures MFINDEX against CNTVCT in three clock setups (see
 * platform/xhci.c), puts every register back, returns to device mode and reports over the USB log.
 */
#include <stdint.h>
#include "../../platform/sys.h"
#include "../../platform/fb.h"
#include "../../platform/usbnet.h"
#include "../../platform/xhci.h"

static struct xhci_clk ck;

static const char *rcg_src(uint32_t cfg)
{
	switch ((cfg >> 8) & 7) {
	case 0: return "XO 19.2 MHZ";
	case 1: return "GPLL0 600 MHZ";
	case 6: return "GPLL0 EVEN 300 MHZ";
	default: return "?";
	}
}

static unsigned rcg_khz(uint32_t cfg)
{
	unsigned src = (cfg >> 8) & 7, hid = cfg & 0x1f;
	unsigned in = src == 0 ? 19200 : src == 1 ? 600000 : src == 6 ? 300000 : 0;
	return hid ? in * 2 / (hid + 1) : in;		/* divider = (hid + 1) / 2 */
}

static int pc_ready(unsigned ms)
{
	uint64_t t = ticks();
	while (!usbnet_ready() && ms_since(t) < ms)
		usbnet_poll();
	return usbnet_ready();
}

void main(uint64_t dtb)
{
	(void)dtb;
	fb_clear(C_BLACK);
	fb_color(C_GREEN);
	fb_puts("SWEETONE3K USBCLK (M5A): XHCI FRAME CLOCK TEST, NO VBUS, PC STAYS PLUGGED IN\n");
	fb_color(C_WHITE);
	kprintf("BUILD %s\n", BUILD_ID);
	int us = usbnet_start();
	kprintf("USB LOG: START %d, %s\n", us, pc_ready(15000) ? "PC CONNECTED" : "NO PC");
	usbnet_flush(2000);
	delay_ms(1000);
	usbnet_flush(1000);

	kprintf("STOPPING THE USB LOG FOR ABOUT 1 S (HOST MODE, NO PORT POWER)\n");
	usbnet_flush(1000);
	usbnet_stop();
	uint64_t t0 = ticks();
	int rc = xhci_clock_test(&ck);
	unsigned test_ms = (unsigned)ms_since(t0);
	int rs = usbnet_restart();
	int back = rs == 0 && pc_ready(30000);
	usbnet_flush(2000);

	kprintf("CLOCK TEST: RC %d IN %u MS; USB LOG RESTART %d, PC %s\n", rc, test_ms, rs, back ? "BACK" : "NOT BACK");
	kprintf("FOUND: GUCTL %08x (REFCLKPER %u NS) GFLADJ %08x GCTL %08x\n", ck.guctl0, ck.guctl0 >> 22, ck.gfladj0,
		ck.gctl0);
	kprintf("FOUND: MOCK UTMI RCG CMD %08x CFG %08x (%s, HID %u = %u KHZ) CBCR %08x\n", ck.utmi_cmd0, ck.utmi_cfg0,
		rcg_src(ck.utmi_cfg0), ck.utmi_cfg0 & 0x1f, rcg_khz(ck.utmi_cfg0), ck.utmi_cbcr0);
	static const char *const name[3] = { "V0 AS FOUND", "V1 UTMI CLK -> XO 19.2 MHZ", "V2 GUCTL/GFLADJ FOR 60 MHZ" };
	for (int v = 0; v < 3; v++)
		kprintf("%s: RC %d, %u MICROFRAMES/S (WANT 8000, RATIO %u.%03u); GUCTL %08x GFLADJ %08x UTMI CFG %08x\n",
			name[v], ck.rc[v], ck.uframes_per_s[v], ck.uframes_per_s[v] / 8000,
			ck.uframes_per_s[v] % 8000 * 1000 / 8000, ck.guctl[v], ck.gfladj[v], ck.utmi_cfg[v]);
	kprintf("RCG SWITCH RC %d, BACK RC %d; AT END: GUCTL %08x GFLADJ %08x UTMI CFG %08x (%s)\n", ck.rcg_rc,
		ck.rcg_back_rc, ck.guctl_end, ck.gfladj_end, ck.utmi_cfg_end,
		ck.guctl_end == ck.guctl0 && ck.gfladj_end == ck.gfladj0 && ck.utmi_cfg_end == ck.utmi_cfg0 ?
		"ALL AS FOUND" : "DIFFERENT");
	int good = -1;
	for (int v = 0; v < 3; v++)
		if (!ck.rc[v] && ck.uframes_per_s[v] > 7920 && ck.uframes_per_s[v] < 8080)
			good = v;
	fb_color(good >= 0 ? C_GREEN : C_RED);
	if (good >= 0)
		kprintf("RESULT: CLOCK TEST DONE: %s GIVES 1 MS FRAMES\n", name[good]);
	else
		kprintf("RESULT: CLOCK TEST DONE: NO VARIANT GIVES 1 MS FRAMES\n");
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
