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
#include "../../platform/bthost.h"
#include <string.h>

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

/* ---- B2: A2DP sink session. Discoverable as SWEETONE3K; the SBC stream is recorded (at most REC_MAX bytes) and
 * dumped into the USB log afterwards ("S <hex offset> <base64>"; tools/sbclog.py rebuilds the .sbc for ffmpeg). */
#define SESSION_MS	(5u * 60u * 1000u)	/* at most 5 min in all */
#define REC_MAX		(1200u * 1024u)		/* ~30 s at 328 kbit/s */
static uint8_t rec[REC_MAX];
static uint32_t rec_n, rec_pkts_dropped;

static void on_media(const uint8_t *sbc, unsigned len, unsigned frames, uint32_t ts)
{
	(void)frames, (void)ts;
	if (rec_n + len > REC_MAX) {
		rec_pkts_dropped++;
		return;
	}
	memcpy(rec + rec_n, sbc, len);
	rec_n += len;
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

static void dump_sbc(void)
{
	if (!rec_n || !usbnet_ready())
		return;
	const struct bthost_sbc_cfg *c = bthost_config();
	kprintf("SBC BEGIN %u BYTES, %u HZ, %u CH (LOG ONLY)\n", rec_n, c->rate, c->channels);
	usbnet_flush(1000);
	static char line[32 + 1024 + 2];
	uint32_t sum = 0, lines = 0;
	for (uint32_t i = 0; i < rec_n; i += 768) {
		unsigned n = rec_n - i < 768 ? rec_n - i : 768, k = 0;
		line[k++] = 'S', line[k++] = ' ';
		for (int sh = 20; sh >= 0; sh -= 4)
			line[k++] = "0123456789abcdef"[(i >> sh) & 15];
		line[k++] = ' ';
		k += b64(line + k, rec + i, n);
		line[k++] = '\n';
		log_write(line, k);
		for (unsigned j = 0; j < n; j++)
			sum += rec[i + j];
		if ((++lines & 15) == 0) {
			usbnet_flush(3000);
			if (!usbnet_ready()) {
				kprintf("SBC DUMP ABORTED AT %u (USB LOG GONE)\n", i);
				return;
			}
		}
	}
	usbnet_flush(3000);
	kprintf("SBC END %u BYTES, %u LINES, SUM %x\n", rec_n, lines, sum);
}

static void a2dp_session(void)
{
	fb_color(C_YELLOW);
	kprintf("%6lu >>> ON YOUR PHONE: BLUETOOTH, PAIR WITH \"SWEETONE3K\", THEN PLAY MUSIC (UP TO 5 MIN; 30 S ARE RECORDED)\n",
		now_ms());
	fb_color(C_WHITE);
	bthost_on_media(on_media);
	uint64_t t = ticks(), last = t, stream_t = 0;
	int was_conn = 0, was_stream = 0;
	while (ms_since(t) < SESSION_MS) {
		bthost_poll();
		usbnet_poll();
		int conn = bthost_connected(), str = bthost_streaming();
		if (str && !was_stream)
			stream_t = ticks();
		if (conn != was_conn || str != was_stream || ms_since(last) >= 5000) {
			const struct bthost_stats *h = bthost_stats();
			kprintf("%6lu BT %s%s: %u PACKETS, %u FRAMES, %u BYTES, %u LOST, %u BAD; RECORDED %u BYTES\n", now_ms(),
				conn ? "CONNECTED" : "WAITING", str ? ", STREAMING" : "", h->media_pkts, h->media_frames,
				h->media_bytes, h->media_lost, h->media_bad, rec_n);
			last = ticks();
		}
		was_conn = conn, was_stream = str;
		if (rec_n + 2048 > REC_MAX || (stream_t && !str && rec_n && ms_since(stream_t) > 10000))
			break;				/* recording full, or the music stopped after a while */
	}
	const struct bthost_stats *h = bthost_stats();
	kprintf("A2DP: %u CONNECTIONS, %u PAIRINGS (%u FAILED), KEYS GIVEN %u MISSING %u, %u L2CAP CHANNELS, %u SDP REQUESTS, "
		"%u AVDTP COMMANDS (%u REJECTED), %u STARTS, %u SUSPENDS\n", h->connections, h->pairings, h->pair_fail, h->keys_given,
		h->keys_missing, h->l2cap_open, h->sdp_requests, h->avdtp_cmds, h->avdtp_rejects, h->starts, h->suspends);
	kprintf("A2DP MEDIA: %u PACKETS, %u SBC FRAMES, %u BYTES, %u LOST, %u BAD; RECORDED %u BYTES (%u PACKETS NOT RECORDED)\n",
		h->media_pkts, h->media_frames, h->media_bytes, h->media_lost, h->media_bad, rec_n, rec_pkts_dropped);
	dump_sbc();
}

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
		usbnet_flush(1000);
		rc = bthost_init("SWEETONE3K") ? -105 : 0;
	}
	if (!rc)
		a2dp_session();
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
