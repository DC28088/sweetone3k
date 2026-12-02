/*
 * SweetOne3K touchdiag: bring up the GT9896 touchscreen from bare metal (platform/touch.c: QUP clocks, GENI I2C,
 * L11C over RPMh, enable/reset GPIOs, product id), then for 60 s draw a square under every finger and log the
 * contacts. The PC stays plugged in (USB log live); the USER only touches the screen.
 */
#include <stdint.h>
#include "../../platform/sys.h"
#include "../../platform/fb.h"
#include "../../platform/usbnet.h"
#include "../../platform/smem.h"
#include "../../platform/rpmh.h"
#include "../../platform/touch.h"

#ifndef BUILD_ID
#define BUILD_ID "unknown"
#endif

#define RUN_MS	60000

static uint64_t t0;
static unsigned long now_ms(void) { return (unsigned long)ms_since(t0); }

static void box(int cx, int cy, int r, uint32_t c)
{
	for (int y = cy - r; y <= cy + r; y++) {
		if (y < 0 || y >= FB_H)
			continue;
		volatile uint32_t *row = (volatile uint32_t *)(FB_BASE + (uintptr_t)y * FB_STRIDE);
		for (int x = cx - r; x <= cx + r; x++)
			if (x >= 0 && x < FB_W)
				row[x] = c;
	}
}

static int vrm_on(const char *name, unsigned mv, unsigned mode)
{
	uint32_t addr, aoff, alen;
	if (rpmh_lookup(name, &addr, &aoff, &alen))
		return -1;
	int r1 = rpmh_write(addr + 0, mv, 200), r2 = rpmh_write(addr + 8, mode, 200), r3 = rpmh_write(addr + 4, 1, 200);
	kprintf("%6lu RPMH %s @%x: %u MV MODE %u ON (RC %d %d %d)\n", now_ms(), name, addr, mv, mode, r1, r2, r3);
	return r1 || r2 || r3;
}

void main(uint64_t dtb)
{
	(void)dtb;
	t0 = ticks();
	fb_clear(C_BLACK);
	fb_color(C_GREEN);
	fb_puts("SWEETONE3K TOUCHDIAG: GT9896 TOUCHSCREEN FROM BARE METAL\n");
	fb_color(C_WHITE);
	kprintf("BUILD %s\n", BUILD_ID);
	int us = usbnet_start();
	uint64_t tu = ticks();
	while (us == 0 && !usbnet_ready() && ms_since(tu) < 15000)
		usbnet_poll();
	kprintf("USB LOG: START %d, %s\n", us, usbnet_ready() ? "PC CONNECTED" : "NO PC");

	struct touch_info ti;
	int rc = touch_prepare(&ti);
	kprintf("%6lu TOUCH PREPARE: RC %d STAGE %d; GCC VOTE %x RCG %x CFG %x; SE FW %x HW TX %x RX %x\n", now_ms(), rc,
		ti.stage, ti.gcc_vote, ti.rcg, ti.rcg_cfg, ti.se_fw, ti.se_hw_tx, ti.se_hw_rx);
	usbnet_flush(1000);
	if (!rc) {
		struct rpmh_info ri;
		int sm = smem_init(), rr = rpmh_init(&ri);
		kprintf("%6lu SMEM %d RPMH %d\n", now_ms(), sm, rr);
		rc = rr ? -50 : vrm_on("ldoc11", 3200, 7) ? -51 : touch_start(&ti);
		kprintf("%6lu TOUCH START: RC %d STAGE %d; PRODUCT \"%c%c%c%c\" FW %02x.%02x.%02x.%02x\n", now_ms(), rc, ti.stage,
			ti.pid[0] >= 32 && ti.pid[0] < 127 ? ti.pid[0] : '?', ti.pid[1] >= 32 && ti.pid[1] < 127 ? ti.pid[1] : '?',
			ti.pid[2] >= 32 && ti.pid[2] < 127 ? ti.pid[2] : '?', ti.pid[3] >= 32 && ti.pid[3] < 127 ? ti.pid[3] : '?',
			ti.fw[0], ti.fw[1], ti.fw[2], ti.fw[3]);
	}
	usbnet_flush(1000);
	unsigned downs = 0, logged = 0, max_fingers = 0;
	if (!rc) {
		fb_color(C_YELLOW);
		kprintf("%6lu >>> TOUCH THE SCREEN NOW: DRAW WITH ONE OR MORE FINGERS FOR 60 S\n", now_ms());
		fb_color(C_WHITE);
		static const uint32_t col[TOUCH_MAXP] = { 0xffff4040, 0xff40ff40, 0xff4080ff, 0xffffff40, 0xffff40ff,
							  0xff40ffff, 0xffffa040, 0xffa0a0ff, 0xffffffff, 0xff80ff80 };
		struct touch_point p[TOUCH_MAXP];
		int prev_n = 0;
		uint64_t t = ticks();
		while (ms_since(t) < RUN_MS) {
			usbnet_poll();
			int n = touch_poll(p, TOUCH_MAXP);
			if (n < 0)
				continue;
			for (int i = 0; i < n; i++)
				box(p[i].x, p[i].y, 12, col[p[i].id % TOUCH_MAXP]);
			if (n > prev_n)
				downs++;
			if ((unsigned)n > max_fingers)
				max_fingers = (unsigned)n;
			if (n != prev_n && logged < 40) {	/* log finger-count changes only (drawing stays fast) */
				logged++;
				kprintf("%6lu TOUCH: %d FINGER%s", now_ms(), n, n == 1 ? "" : "S");
				for (int i = 0; i < n; i++)
					kprintf(" #%u (%u,%u)", p[i].id, p[i].x, p[i].y);
				kprintf("\n");
			}
			prev_n = n;
			for (uint64_t w = ticks(); ms_since(w) < 2;)	/* ~500 polls/s */
				;
		}
	}
	const struct touch_stats *s = touch_stats();
	fb_color(rc ? C_RED : C_GREEN);
	kprintf("RESULT: TOUCH %s: %u FRAMES, %u TOUCH-DOWNS, UP TO %u FINGERS; %u ERRORS (%u NACK, %u TIMEOUT, %u "
		"CHECKSUM), %u ABORTS\n", rc ? "NOT UP" : "WORKS", s->frames, downs, max_fingers, s->errors, s->nacks, s->timeouts,
		s->bad_sum, s->aborts);
	fb_color(C_WHITE);
	usbnet_flush(3000);
	halt_for_fastboot();
}

void secondary_main(uint64_t idx)
{
	(void)idx;
	for (;;)
		__asm__ volatile("wfe");
}
