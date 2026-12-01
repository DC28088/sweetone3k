/*
 * M5b audiodiag, stage 1: boot the ADSP (LPASS Q6) from bare metal and watch it come up.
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

void main(uint64_t dtb)
{
	fb_clear(C_BLACK);
	head("SWEETONE3K AUDIODIAG (M5B) STAGE 1\n");
	kprintf("ADSP BOOT, BUILD %s\n\n", BUILD_ID);

	struct initrd rd = { 0, 0 };
	if (fdt_walk((const void *)dtb, fdt_initrd, &rd) < 0 || rd.end <= rd.start)
		fail("NO RAMDISK IN /CHOSEN", 0);
	const uint8_t *pl = (const uint8_t *)rd.start;
	int nf = payload_check(pl, rd.end - rd.start);
	kprintf("PAYLOAD AT %lx: %d FILES, %lu BYTES\n", rd.start, nf, rd.end - rd.start);
	if (nf < 0)
		fail("PAYLOAD", nf);
	struct payload_file mdt;
	if (payload_find(pl, "adsp.mdt", &mdt))
		fail("ADSP.MDT NOT IN PAYLOAD", 0);

	head("\nSMEM\n");
	int np = smem_init();
	kprintf("PARTITIONS VISIBLE: %d, APPS-ADSP: %s\n", np, smem_has_partition(SMEM_HOST_ADSP) ? "YES" : "NO");
	if (np < 0 || !smem_has_partition(SMEM_HOST_ADSP))
		fail("NO SMEM APPS-ADSP PARTITION", np);
	uint32_t v0 = 0;
	kprintf("ADSP SLAVE-KERNEL BEFORE: %s %x\n", adsp_state(&v0) ? "NONE" : "PRESENT", v0);

	head("\nRPMH\n");
	struct rpmh_info ri;
	int r = rpmh_init(&ri);
	kprintf("RSC ID %x, %u TCS, %u CMDS/TCS\nCMD-DB %x + %x -> %d\n", ri.rsc_id, ri.tcs_count, ri.cmds_per_tcs,
		ri.db_pa, ri.db_size, r);
	if (r)
		fail("RPMH INIT", r);
	const char *arcs[2] = { "lcx.lvl", "lmx.lvl" };
	for (int i = 0; i < 2; i++) {
		uint32_t addr;
		unsigned top, nl;
		if (rpmh_arc_top(arcs[i], &addr, &top, &nl))
			fail("ARC NOT IN CMD-DB", i);
		uint64_t t0 = ticks();
		int w = rpmh_write(addr, top, 200);
		kprintf("VOTE %s ADDR %x LEVEL %u/%u -> %d (%lu MS)\n", arcs[i], addr, top, nl, w, ms_since(t0));
		if (w)
			fail("RPMH VOTE", w);
	}

	head("\nSMP2P\n");
	uint64_t out;
	if (smp2p_out_create(&out))
		fail("SMP2P OUT ITEM 429", 0);
	kprintf("OUT ITEM 429 AT %lx, %u ENTRIES\n", out, rd32(out + 12) >> 16);

	head("\nTRUSTZONE PAS 1 (ADSP)\n");
	struct pas_args pa = { PAS_ADSP, pl, "adsp", ADSP_PA, ADSP_SIZE, META_PA, "adsp" };
	struct pas_report rep = { 0 };
	int p = pas_load(&pa, &rep);
	kprintf("PHDRS %u, HASH SEG %d, RELOC %d, META %u B\n", rep.phnum, rep.hash_index, rep.relocatable, rep.meta_len);
	kprintf("INIT_IMAGE %ld/%lx  MEM_SETUP %ld/%lx\n", rep.rc_init, rep.r1_init, rep.rc_setup, rep.r1_setup);
	kprintf("%u SEGMENTS, %lu BYTES IN %lu MS\n", rep.segments, rep.bytes, rep.copy_ms);
	kprintf("AOP LOAD_STATE -> %d\n", rep.rc_qmp);
	kprintf("AUTH_AND_RESET %ld/%lx IN %lu MS\n", rep.rc_auth, rep.r1_auth, rep.auth_ms);
	if (p)
		fail("PAS AT STEP", rep.step);

	head("\nADSP STATE (30 S)\n");
	uint64_t t0 = ticks();
	uint32_t last = 0xffffffffu;
	int ready = 0, fatal = 0, lines = 0;
	while (ms_since(t0) < 30000 && lines < 12) {
		uint32_t v;
		if (adsp_state(&v) == 0 && v != last) {
			kprintf("%5lu MS: SLAVE-KERNEL %x%s%s%s%s\n", ms_since(t0), v, v & 1 ? " ERR-FATAL" : "",
				v & 2 ? " READY" : "", v & 4 ? " UNVOTE" : "", v & 8 ? " STOP-ACK" : "");
			last = v;
			lines++;
			if (v & 2)
				ready = 1;
			if ((v & 1) && !fatal) {
				fatal = 1;
				crash_reason();
			}
		}
	}
	if (last == 0xffffffffu)
		kprintf("NO SLAVE-KERNEL ENTRY IN 30 S\n");
	uint64_t gp;
	uint32_t gs;
	kprintf("GLINK SMEM ITEMS 478/479/480: %s %s %s\n",
		smem_get(SMEM_HOST_ADSP, 478, &gp, &gs) ? "-" : "Y", smem_get(SMEM_HOST_ADSP, 479, &gp, &gs) ? "-" : "Y",
		smem_get(SMEM_HOST_ADSP, 480, &gp, &gs) ? "-" : "Y");

	fb_color(ready && !fatal ? C_GREEN : C_RED);
	kprintf("\nRESULT: %s\n", ready && !fatal ? "ADSP UP AND STILL READY AFTER 30 S" :
				 ready ? "ADSP CAME UP, THEN FAILED" : "ADSP NOT READY");
	fb_color(C_GREEN);
	fb_puts("PLEASE PHOTOGRAPH THIS SCREEN.\n");
	halt_for_fastboot();
}

/* No secondary cores in this stage. */
void secondary_main(uint64_t idx)
{
	(void)idx;
	for (;;)
		__asm__ volatile("wfe");
}
