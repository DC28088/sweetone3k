/*
 * SweetOne3K btdiag (B1): bring up the WCN3990 Bluetooth controller from bare metal (platform/bt.c): QUP0 SE3 UART,
 * pins, rails over RPMh, power pulses, HCI Reset + versions at the ROM, rampatch + NVM download at 3 Mbaud with
 * in-band sleep, HCI Reset, versions and BD address with the patch; then 20 s idle (the controller should go to
 * sleep) and one more command (the wake handshake). The PC stays plugged in (USB log); nothing to do on the phone.
 * The BD address is a device identifier: it is logged masked.
 */
#include <stdint.h>
#include "../../platform/sys.h"
#include "../../platform/fb.h"
#include "../../platform/fdt.h"
#include "../../platform/usbnet.h"
#include "../../platform/smem.h"
#include "../../platform/rpmh.h"
#include "../../platform/payload.h"
#include "../../platform/bt.h"

#ifndef BUILD_ID
#define BUILD_ID "unknown"
#endif

#define OPER_BAUD	3000000u

struct initrd {
	uint64_t start, end;
};

static int name_is(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}


static int fdt_initrd(const char *path, const char *name, const uint8_t *v, uint32_t len, void *ctx)
{
	struct initrd *r = ctx;
	if (!name_is(path, "/chosen"))
		return 0;
	uint64_t x = len == 8 ? (uint64_t)be32(v) << 32 | be32(v + 4) : be32(v);
	if (name_is(name, "linux,initrd-start"))
		r->start = x;
	else if (name_is(name, "linux,initrd-end"))
		r->end = x;
	return 0;
}

static uint64_t t0;
static unsigned long now_ms(void) { return (unsigned long)ms_since(t0); }

static void result(int rc, const struct bt_info *bi)
{
	const struct bt_stats *s = bt_stats();
	fb_color(rc ? C_RED : C_GREEN);
	kprintf("RESULT: BLUETOOTH %s: RC %d STAGE %d; QCA PRODUCT %x SOC %x ROM %x PATCH %x -> %x; HCI %u LMP %u SUB %x "
		"MANUFACTURER %x; BAUD %u\n", rc ? "NOT UP" : "CONTROLLER UP WITH FIRMWARE", rc, bi->stage, bi->product_id,
		bi->soc_id, bi->rom_ver, bi->patch_ver_before, bi->patch_ver_after, bi->hci_ver, bi->lmp_ver, bi->lmp_sub,
		bi->manufacturer, bi->baud);
	fb_color(C_WHITE);
	kprintf("BT STATS: %u COMMANDS, %u RX BYTES, %u RX FIFO ERRORS, %u TIMEOUTS, %u UNMATCHED; IBS: %u SLEEP_IND, %u "
		"WAKE_IND RX, %u WAKE_IND TX, %u WAKE_ACK TX, %u WAKE FAILURES\n", s->tx_pkts, s->rx_bytes, s->rx_fifo_err,
		s->timeouts, s->garbage, s->ibs_sleep, s->ibs_wake_rx, s->ibs_wake_tx, s->ibs_ack_tx, s->wake_fail);
}

void main(uint64_t dtb)
{
	t0 = ticks();
	fb_clear(C_BLACK);
	fb_color(C_GREEN);
	fb_puts("SWEETONE3K BTDIAG (B1): WCN3990 BLUETOOTH FROM BARE METAL\n");
	fb_color(C_WHITE);
	kprintf("BUILD %s\n", BUILD_ID);
	int us = usbnet_start();
	uint64_t tu = ticks();
	while (us == 0 && !usbnet_ready() && ms_since(tu) < 15000)
		usbnet_poll();
	kprintf("USB LOG: START %d, %s\n", us, usbnet_ready() ? "PC CONNECTED" : "NO PC");

	struct bt_info bi = { 0 };
	int rc = 0;
	struct initrd rd = { 0, 0 };
	struct payload_file patch, nvm;
	const uint8_t *pl = 0;
	if (fdt_walk((const void *)dtb, fdt_initrd, &rd) < 0 || rd.end <= rd.start)
		rc = -100;
	else if (pl = (const uint8_t *)rd.start, payload_check(pl, rd.end - rd.start) < 0)
		rc = -101;
	else if (payload_find(pl, "bt/crbtfw21.tlv", &patch) || payload_find(pl, "bt/crnv21.bin", &nvm))
		rc = -102;
	kprintf("%6lu PAYLOAD: RC %d (PATCH %lu BYTES, NVM %lu BYTES)\n", now_ms(), rc, rc ? 0ul : (unsigned long)patch.size,
		rc ? 0ul : (unsigned long)nvm.size);
	if (!rc) {
		struct rpmh_info ri;
		int sm = smem_init(), rr = rpmh_init(&ri);
		kprintf("%6lu SMEM %d RPMH %d\n", now_ms(), sm, rr);
		if (rr)
			rc = -103;
	}
	usbnet_flush(1000);
	if (!rc) {
		rc = bt_open(&bi);
		kprintf("%6lu BT OPEN: RC %d STAGE %d\n", now_ms(), rc, bi.stage);
		usbnet_flush(1000);
	}
	if (!rc) {
		rc = bt_power_on(&bi);
		kprintf("%6lu BT POWER ON: RC %d\n", now_ms(), rc);
		usbnet_flush(1000);
	}
	if (!rc) {
		rc = bt_setup(&bi, patch.data, (uint32_t)patch.size, nvm.data, (uint32_t)nvm.size, OPER_BAUD, 1);
		kprintf("%6lu BT SETUP: RC %d STAGE %d\n", now_ms(), rc, bi.stage);
		usbnet_flush(1000);
	}
	if (!rc) {
		int zero = 1;
		for (unsigned i = 0; i < 6; i++)
			zero &= !bi.bdaddr[i];
		kprintf("%6lu BT BD_ADDR: %s (MASKED: XX:XX:XX:XX:XX:XX)\n", now_ms(), zero ? "ALL ZERO" : "SET");
		/* idle: with in-band sleep on, the controller should announce SLEEP_IND; then wake it for one command */
		kprintf("%6lu BT IDLE 20 S\n", now_ms());
		for (uint64_t t = ticks(); ms_since(t) < 20000;) {
			bt_poll();
			usbnet_poll();
		}
		uint8_t r[64];
		unsigned n = 0;
		int e = bt_hci_cmd(0x1001, 0, 0, r, &n, 2000);
		kprintf("%6lu BT READ LOCAL VERSION AFTER IDLE: %s (%d)\n", now_ms(), e ? "NO REPLY" : "OK", e);
		if (e)
			rc = -104;
	}
	result(rc, &bi);
	usbnet_flush(3000);
	halt_for_fastboot();
}

void secondary_main(uint64_t idx)
{
	(void)idx;
	for (;;)
		__asm__ volatile("wfe");
}
