/*
 * M5b audiodiag, stages 1+2: boot the ADSP (LPASS Q6) from bare metal, open its GLINK edge, answer QRTR and
 * pd-mapper, then ask APR (apr_audio_svc) for the ADSP state (AVCS GET_STATE; 1 = running).
 * Sequence as ios-sweet's wland `adsp` (OBSERVED working on sweet, READY after ~110-139 ms there):
 *   RPMh proxy votes lcx/lmx (top levels) -> SMP2P outbound item 429 ("master-kernel", "sleepstate" = awake)
 *   -> TrustZone PAS 1: init_image, mem_setup 0x95700000+0x2600000, segments, AOP load_state adsp, auth_and_reset
 *   -> watch the ADSP's inbound SMP2P item 443 "slave-kernel" (bit 0 err-fatal, 1 ready, 2 proxy-unvote, 3 stop-ack)
 * The MMU stays off: every access is a Device access (like ios-sweet's /dev/pmem path). No storage access.
 * Nothing else is started: no modem, no GLINK/QRTR yet, so the ADSP's later behaviour without them is part of
 * what this stage observes.
 */
#include "../../platform/sys.h"
#include "../../platform/fb.h"
#include "../../platform/fdt.h"
#include "../../platform/payload.h"
#include "../../platform/qcom.h"
#include "../../platform/smem.h"
#include "../../platform/rpmh.h"
#include "../../platform/qmp.h"
#include "../../platform/pas.h"
#include "../../platform/glink.h"
#include "../../platform/adspedge.h"
#include "../../platform/qrtr.h"
#include "../../audio/sweet_apr.h"
#include "../../platform/usbnet.h"

#ifndef BUILD_ID
#define BUILD_ID "unknown"
#endif

#define PAS_ADSP	1
#define ADSP_PA		0x95700000UL
#define ADSP_SIZE	0x02600000UL
#define META_PA		0x80180000UL	/* scratch in our own 2 MB load block (ABL put the image at 0x80080000) */
#define SMP2P_OUT	429
#define SMP2P_IN	443
#define SMP2P_MAGIC	0x504d5324u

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

static void wr_name(uint64_t pa, const char *name)
{
	uint32_t w[4] = { 0, 0, 0, 0 };
	for (unsigned i = 0; i < 16 && name[i]; i++)
		w[i / 4] |= (uint32_t)(uint8_t)name[i] << (8 * (i % 4));
	for (unsigned i = 0; i < 4; i++)
		wr32(pa + 4 * i, w[i]);
}

static int rd_name_is(uint64_t pa, const char *want)
{
	for (unsigned i = 0; i < 16; i++) {
		char c = (char)(rd32(pa + (i & ~3u)) >> (8 * (i & 3)));
		if (c != want[i])
			return 0;
		if (!c)
			return 1;
	}
	return 1;
}

/* Outbound SMP2P item (apps -> ADSP): "master-kernel" (bit 0 = stop request) and "sleepstate" (bit 0 = awake). */
static int smp2p_out_create(uint64_t *out)
{
	uint64_t pa;
	if (smem_alloc(SMEM_HOST_ADSP, SMP2P_OUT, 20 + 16 * 20, &pa))
		return -1;
	if (rd32(pa) != SMP2P_MAGIC) {
		wr32(pa + 8, 0 | (2u << 16));		/* local pid 0 (apps), remote pid 2 (ADSP) */
		wr32(pa + 12, 16 | (2u << 16));		/* 16 entries total, 2 valid */
		wr32(pa + 16, 0);
		wr_name(pa + 20, "master-kernel");
		wr32(pa + 36, 0);
		wr_name(pa + 40, "sleepstate");
		wr32(pa + 56, 1);
		wr32(pa, SMP2P_MAGIC);
		dsb();
		wr32(pa + 4, 1 | (1u << 8));		/* version 1, features */
	}
	wr32(pa + 36, rd32(pa + 36) & ~1u);		/* no stop request */
	ipc_kick(IPC_ADSP_SMP2P);
	*out = pa;
	return 0;
}

/* 0 and *v = "slave-kernel" bits, or -1 while the ADSP has not created its item/entry. */
static int adsp_state(uint32_t *v)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_ADSP, SMP2P_IN, &pa, &sz) || rd32(pa) != SMP2P_MAGIC)
		return -1;
	uint32_t n = rd32(pa + 12) >> 16;
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint64_t e = pa + 20 + 20UL * i;
		if (rd_name_is(e, "slave-kernel")) {
			*v = rd32(e + 16);
			return 0;
		}
	}
	return -1;
}

static void crash_reason(void)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_ADSP, 423, &pa, &sz)) {
		kprintf("SMEM 423 (CRASH REASON) ABSENT\n");
		return;
	}
	fb_puts("REASON: ");
	for (uint32_t i = 0; i < sz && i < 120; i++) {
		char c = (char)(rd32(pa + (i & ~3u)) >> (8 * (i & 3)));
		if (!c)
			break;
		fb_putc(c >= 32 && c < 127 ? c : ' ');
	}
	fb_putc('\n');
}

static void head(const char *s)
{
	fb_color(C_GREEN);
	fb_puts(s);
	fb_color(C_WHITE);
}

static void fail(const char *what, long code)
{
	fb_color(C_RED);
	kprintf("FAILED: %s (%ld)\n", what, code);
	halt_for_fastboot();
}

/* ---- stage 2: GLINK edge, QRTR/pd-mapper, APR ---- */

static int apr_state = -1;
static unsigned apr_rx_count;

static void apr_rx(const uint8_t *p, size_t n)
{
	struct sweet_apr_msg m;
	apr_rx_count++;
	if (sweet_apr_parse(p, n, &m)) {
		kprintf("%5lu APR: MALFORMED %u BYTES\n", edge_ms(), (unsigned)n);
		return;
	}
	if (m.opcode == AVCS_CMDRSP_ADSP_EVENT_GET_STATE && m.payload_len >= 4) {
		apr_state = (int)(m.payload[0] | m.payload[1] << 8 | m.payload[2] << 16 | (uint32_t)m.payload[3] << 24);
		kprintf("%5lu APR: ADSP STATE %d (%s)\n", edge_ms(), apr_state, apr_state == 1 ? "RUNNING" : "?");
	} else {
		uint32_t op = 0, st = 0;
		if (!sweet_apr_basic_result(&m, &op, &st))
			kprintf("%5lu APR: RESULT OP %x STATUS %u\n", edge_ms(), op, st);
		else
			kprintf("%5lu APR: OPCODE %x FROM %u:%u\n", edge_ms(), m.opcode, m.src_domain, m.src_svc);
	}
}

void main(uint64_t dtb)
{
	fb_clear(C_BLACK);
	head("SWEETONE3K AUDIODIAG (M5B) STAGES 1+2\n");
	kprintf("BUILD %s\n", BUILD_ID);

	/* USB log first: the PC (tools/usblog.py) receives everything printed from here on. */
	int us = usbnet_start();
	uint64_t tu = ticks();
	while (us == 0 && !usbnet_ready() && ms_since(tu) < 15000)
		usbnet_poll();
	const struct usbnet_stats *ust = usbnet_stats();
	kprintf("USB LOG: START %d, %s AFTER %lu MS (SPEED %u, RESETS %u)\n", us,
		usbnet_ready() ? "PC CONNECTED" : "NO PC", ms_since(tu), ust->speed, ust->resets);

	struct initrd rd = { 0, 0 };
	if (fdt_walk((const void *)dtb, fdt_initrd, &rd) < 0 || rd.end <= rd.start)
		fail("NO RAMDISK IN /CHOSEN", 0);
	const uint8_t *pl = (const uint8_t *)rd.start;
	int nf = payload_check(pl, rd.end - rd.start);
	if (nf < 0)
		fail("PAYLOAD", nf);
	struct payload_file mdt;
	if (payload_find(pl, "adsp.mdt", &mdt))
		fail("ADSP.MDT NOT IN PAYLOAD", 0);

	head("STAGE 1: ADSP BOOT\n");
	int np = smem_init();
	if (np < 0 || !smem_has_partition(SMEM_HOST_ADSP))
		fail("NO SMEM APPS-ADSP PARTITION", np);
	struct rpmh_info ri;
	int r = rpmh_init(&ri);
	if (r)
		fail("RPMH INIT", r);
	const char *arcs[2] = { "lcx.lvl", "lmx.lvl" };
	for (int i = 0; i < 2; i++) {
		uint32_t addr;
		unsigned top, nl;
		if (rpmh_arc_top(arcs[i], &addr, &top, &nl))
			fail("ARC NOT IN CMD-DB", i);
		int w = rpmh_write(addr, top, 200);
		if (w)
			fail("RPMH VOTE", w);
	}
	uint64_t out;
	if (smp2p_out_create(&out))
		fail("SMP2P OUT ITEM 429", 0);
	struct pas_args pa = { PAS_ADSP, pl, "adsp", ADSP_PA, ADSP_SIZE, META_PA, "adsp" };
	struct pas_report rep = { 0 };
	int p = pas_load(&pa, &rep);
	kprintf("PAS: INIT %ld SETUP %ld AUTH %ld, %lu BYTES\n", rep.rc_init, rep.rc_setup, rep.rc_auth, rep.bytes);
	if (p)
		fail("PAS AT STEP", rep.step);
	uint64_t t0 = ticks();
	uint32_t v = 0, last = 0xffffffffu;
	while (ms_since(t0) < 2000 && !(adsp_state(&v) == 0 && (v & 2)))
		usbnet_poll();
	kprintf("SLAVE-KERNEL %x AFTER %lu MS\n", v, ms_since(t0));
	if (!(v & 2) || (v & 1))
		fail("ADSP NOT READY", (long)v);
	last = v;

	head("STAGE 2: GLINK / QRTR / APR (TIME IN MS)\n");
	t0 = ticks();
	while (!glink_remote_ready() && ms_since(t0) < 10000)
		usbnet_poll();
	if (!glink_remote_ready())
		fail("NO GLINK RX FIFO (ITEM 480)", 0);
	edge_set_rx(qrtr_rx, apr_rx);
	if (edge_open(1500, t0))
		fail("GLINK OPEN", 0);

	int apr_sent = 0, fatal = 0;
	uint64_t apr_sent_ms = 0;
	while (ms_since(t0) < 60000) {
		edge_poll(5);
		if (!apr_sent && edge_apr_up()) {
			uint8_t b[64];
			size_t n = sweet_apr_avcs_get_state(b, sizeof(b), 0x20, 1);
			if (n && !edge_apr_send(b, n)) {
				apr_sent = 1;
				apr_sent_ms = edge_ms();
				kprintf("%5lu APR: GET_STATE SENT\n", apr_sent_ms);
			}
		}
		if (adsp_state(&v) == 0 && v != last) {
			kprintf("%5lu SLAVE-KERNEL %x%s\n", edge_ms(), v, v & 1 ? " ERR-FATAL" : "");
			last = v;
			if ((v & 1) && !fatal) {
				fatal = 1;
				crash_reason();
			}
		}
		if (apr_state == 1 && edge_ms() > apr_sent_ms + 20000)
			break;	/* answered, then watched for 20 s more */
	}

	edge_summary();
	kprintf("QRTR: HELLO %u LOOKUPS %u SERVERS %u PDM %u TFTP %u\n", qrtr_stats.hello, qrtr_stats.lookups,
		qrtr_stats.servers, qrtr_stats.pd_lookups, qrtr_stats.tftp_requests);
	int ok = apr_state == 1 && !fatal && !qrtr_stats.pd_failures;
	fb_color(ok ? C_GREEN : C_RED);
	if (ok)
		kprintf("RESULT: APR ANSWERS, ADSP RUNNING (STATE 1), NO FAULT\n");
	else if (apr_state == 1)
		kprintf("RESULT: APR ANSWERED, BUT A FAULT FOLLOWED\n");
	else if (apr_sent)
		kprintf("RESULT: APR CHANNEL OPEN, NO STATE ANSWER (RX %u)\n", apr_rx_count);
	else
		kprintf("RESULT: NO APR CHANNEL IN 60 S\n");
	fb_color(C_WHITE);
	kprintf("USB LOG: %lu BYTES SENT, RX %u TX %u FRAMES\n", ust->log_bytes, ust->rx_frames, ust->tx_frames);
	fb_color(C_GREEN);
	fb_puts(usbnet_ready() ? "LOG IS ON THE PC.\n" : "NO USB LOG: PLEASE PHOTOGRAPH THIS SCREEN.\n");
	halt_for_fastboot();
}

/* No secondary cores in this stage. */
void secondary_main(uint64_t idx)
{
	(void)idx;
	for (;;)
		__asm__ volatile("wfe");
}
