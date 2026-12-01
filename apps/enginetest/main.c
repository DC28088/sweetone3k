/*
 * M4 enginetest: TONE3000's A2-Full engine (tone-3000/embedded v2.0.0, cortex-a76 build, unmodified) on the phone.
 * Runs upstream's golden test: weights/a2full.namb over test/golden_input.raw (2 s, 48 kHz), compared with
 * test/golden_a2full_output.raw (NeuralAmpModelerCore's output). Pass criterion as upstream's host_example selftest:
 * max abs error <= 1e-4 x reference peak. Cycle counts from the PMU.
 *   cpu0 (Kryo Silver / A55): blocks 48, 16 and 1.   cpu6 (Kryo Gold / A76): block 48.
 * The payload (ramdisk) is copied into the upper DDR bank before the MMU is turned on.
 */
#include "../../platform/sys.h"
#include "../../platform/fb.h"
#include "../../platform/fdt.h"
#include "../../platform/mmu.h"
#include "../../platform/payload.h"
#include "nam_a2full.h"
#include "namb_reader.h"

#ifndef BUILD_ID
#define BUILD_ID "unknown"
#endif

extern char _head[], _end[], secondary_entry[];

/* ---- small numeric helpers (no libm) ---- */

static double log10_d(double x)
{
	if (!(x > 0))
		return -999.0;
	union { double d; uint64_t u; } v = { x };
	int e = (int)((v.u >> 52) & 0x7ff) - 1023;
	v.u = (v.u & 0x000fffffffffffffULL) | 0x3ff0000000000000ULL;
	double m = v.d, t = (m - 1) / (m + 1), t2 = t * t, s = 0, p = t;
	for (int k = 1; k < 41; k += 2) {
		s += p / k;
		p *= t2;
	}
	return (2 * s + e * 0.6931471805599453) * 0.4342944819032518;
}

/* "d.ddE-xx" */
static void fmt_sci(char *b, double x)
{
	if (!(x > 0)) {
		b[0] = '0', b[1] = 0;
		return;
	}
	int e = 0;
	while (x >= 10)
		x /= 10, e++;
	while (x < 1)
		x *= 10, e--;
	unsigned m = (unsigned)(x * 100 + 0.5);
	if (m >= 1000)
		m /= 10, e++;
	int i = 0;
	b[i++] = (char)('0' + m / 100);
	b[i++] = '.';
	b[i++] = (char)('0' + m / 10 % 10);
	b[i++] = (char)('0' + m % 10);
	b[i++] = 'E';
	b[i++] = e < 0 ? '-' : '+';
	unsigned ae = (unsigned)(e < 0 ? -e : e);
	b[i++] = (char)('0' + ae / 10);
	b[i++] = (char)('0' + ae % 10);
	b[i] = 0;
}

/* tenths, e.g. -1351 for -135.1 */
static long tenths(double x) { return (long)(x * 10 + (x < 0 ? -0.5 : 0.5)); }

/* ---- PMU ---- */

static void pmu_on(void)
{
	wsr(pmccfiltr_el0, 0);
	wsr(pmcntenset_el0, 1UL << 31);
	wsr(pmcr_el0, (rsr(pmcr_el0) & ~8UL) | 1 | 4 | 64);	/* E, reset cycles, no /64, 64-bit cycle counter */
	isb();
}

static unsigned measure_mhz(void)
{
	pmu_on();
	uint64_t c0 = rsr(pmccntr_el0), t0 = ticks(), hz = tick_hz();
	while (ticks() - t0 < hz / 100)
		;
	uint64_t c1 = rsr(pmccntr_el0), t1 = ticks();
	return (unsigned)((c1 - c0) * hz / (t1 - t0) / 1000000);
}

/* ---- arena ---- */

static uint64_t arena_next;
static void *arena_alloc(uint64_t size)
{
	arena_next = (arena_next + 4095) & ~4095UL;
	void *p = (void *)arena_next;
	arena_next += size;
	return p;
}

/* ---- the test ---- */

static const float *g_in, *g_ref;
static uint64_t g_n;
static double g_sig, g_peak;
static const nam_a2full_weights_t *g_weights;

struct result {
	uint64_t cycles;
	double maxe, err;
	int ok;
};

static void run_test(nam_a2full_t *inst, nam_a2full_state_t *state, float *out, int block, struct result *r)
{
	nam_a2full_init(inst, g_weights, state);
	nam_a2full_prewarm(inst);
	pmu_on();
	uint64_t c0 = rsr(pmccntr_el0);
	for (uint64_t s = 0; s < g_n;) {
		int k = (int)(g_n - s < (uint64_t)block ? g_n - s : (uint64_t)block);
		const float *in[1] = { g_in + s };
		float *o[1] = { out + s };
		nam_a2full_process(inst, in, o, k);
		s += (uint64_t)k;
	}
	r->cycles = rsr(pmccntr_el0) - c0;
	double err = 0, maxe = 0;
	for (uint64_t i = 0; i < g_n; i++) {
		double e = (double)out[i] - g_ref[i];
		err += e * e;
		if (e < 0)
			e = -e;
		if (e > maxe)
			maxe = e;
	}
	r->maxe = maxe;
	r->err = err;
	r->ok = maxe <= 1e-4 * g_peak && maxe == maxe;
}

static void print_result(const char *who, int block, const struct result *r, unsigned mhz)
{
	char me[16];
	fmt_sci(me, r->maxe);
	long esr = tenths(10 * log10_d(r->err / g_sig + 1e-300));
	uint64_t cps = r->cycles / g_n;
	/* time for one 48-frame block at the measured clock, in tenths of a microsecond */
	uint64_t us10 = mhz ? cps * 48 * 10 / mhz : 0;
	fb_color(r->ok ? C_WHITE : C_RED);
	kprintf("%s BLOCK %d: %s\n", who, block, r->ok ? "PASS" : "FAIL");
	kprintf("  MAX ERR %s  ESR %ld.%ld DB\n", me, esr / 10, (esr < 0 ? -esr : esr) % 10);
	kprintf("  %lu CYCLES/SAMPLE, 48 FRAMES = %lu.%lu US\n", cps, us10 / 10, us10 % 10);
	kprintf("  @ %u MHZ (BUDGET 1000 US)\n", mhz);
	fb_color(C_WHITE);
}

/* ---- cpu6 job ---- */

struct job {
	volatile uint64_t state, midr;
	volatile unsigned mhz;
	struct result r;
	nam_a2full_t *inst;
	nam_a2full_state_t *st;
	float *out;
};
static struct job job6;

void secondary_main(uint64_t idx)
{
	if (idx == 6) {
		job6.midr = rsr(midr_el1);
		job6.mhz = measure_mhz();
		run_test(job6.inst, job6.st, job6.out, 48, &job6.r);
		dsb();
		job6.state = 1;
		dsb();
	}
	for (;;)
		__asm__ volatile("wfe");
}

/* ---- FDT: where ABL put the ramdisk ---- */

struct initrd {
	uint64_t start, end;
};

static int fdt_initrd(const char *path, const char *name, const uint8_t *v, uint32_t len, void *ctx)
{
	struct initrd *r = ctx;
	if (!(path[0] == '/' && path[1] == 'c' && path[6] == 'n' && path[7] == 0))	/* "/chosen" */
		return 0;
	uint64_t x = len == 8 ? (uint64_t)be32(v) << 32 | be32(v + 4) : be32(v);
	const char *a = "linux,initrd-start", *b = "linux,initrd-end";
	int i = 0;
	while (a[i] && name[i] == a[i])
		i++;
	if (!a[i] && !name[i])
		r->start = x;
	i = 0;
	while (b[i] && name[i] == b[i])
		i++;
	if (!b[i] && !name[i])
		r->end = x;
	return 0;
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
	fb_color(C_GREEN);
	kprintf("SWEETONE3K ENGINETEST (M4)  BUILD %s\n", BUILD_ID);
	fb_puts("TONE3000 A2-FULL, EMBEDDED V2.0.0\n\n");
	fb_color(C_WHITE);

	struct initrd rd = { 0, 0 };
	if (fdt_walk((const void *)dtb, fdt_initrd, &rd) < 0 || rd.end <= rd.start)
		fail("NO RAMDISK IN /CHOSEN", 0);
	uint64_t size = rd.end - rd.start;
	kprintf("RAMDISK %lx + %lx\n", rd.start, size);

	/* MMU off: plain 8-byte copies into the upper bank, then drop any stale cache lines for it. */
	uint64_t *dst = (uint64_t *)ARENA_BASE;
	const volatile uint64_t *src = (const volatile uint64_t *)rd.start;
	for (uint64_t i = 0; i < (size + 7) / 8; i++)
		dst[i] = src[i];
	dcache_inval_range(ARENA_BASE, size + 64);
	arena_next = ARENA_BASE + size;

	int m = mmu_build((uint64_t)_head, (uint64_t)_end);
	if (m)
		fail("MMU BUILD", m);
	dcache_inval_range((uint64_t)_head, (uint64_t)_end - (uint64_t)_head);
	mmu_enable();
	kprintf("MMU + CACHES ON (SCTLR %lx)\n", rsr(sctlr_el1));

	const uint8_t *pl = (const uint8_t *)ARENA_BASE;
	int nf = payload_check(pl, size);
	if (nf < 0)
		fail("PAYLOAD", nf);
	struct payload_file fw, fi, fr;
	if (payload_find(pl, "a2full.namb", &fw) || payload_find(pl, "golden_input.raw", &fi) ||
	    payload_find(pl, "golden_a2full_output.raw", &fr))
		fail("PAYLOAD FILES MISSING", nf);
	kprintf("PAYLOAD %d FILES: NAMB %lu, INPUT %lu, REF %lu BYTES\n", nf, fw.size, fi.size, fr.size);
	if (fi.size != fr.size || fi.size % 4)
		fail("GOLDEN SIZE MISMATCH", (long)fi.size);

	namb_model_t model;
	namb_status_t ns = namb_parse(fw.data, fw.size, &model);
	if (ns == NAMB_OK)
		ns = namb_verify_crc(fw.data, fw.size);
	if (ns == NAMB_OK)
		ns = namb_check_a2full(&model);
	if (ns != NAMB_OK)
		fail(namb_status_str(ns), ns);
	nam_a2full_weights_t *w = arena_alloc(sizeof(nam_a2full_weights_t));
	int lw = nam_a2full_load_weights(w, model.weights, (int)model.weight_count);
	if (lw)
		fail("LOAD WEIGHTS", lw);
	g_weights = w;
	kprintf(".NAMB OK: %u WEIGHTS, CRC OK, A2-FULL SHAPE OK\n", model.weight_count);

	g_in = (const float *)fi.data;
	g_ref = (const float *)fr.data;
	g_n = fi.size / 4;
	for (uint64_t i = 0; i < g_n; i++) {
		double r = g_ref[i];
		g_sig += r * r;
		if (r < 0)
			r = -r;
		if (r > g_peak)
			g_peak = r;
	}
	kprintf("GOLDEN: %lu FRAMES (%lu MS)\n\n", g_n, g_n / 48);

	nam_a2full_t *inst = arena_alloc(sizeof(nam_a2full_t));
	nam_a2full_state_t *st = arena_alloc(sizeof(nam_a2full_state_t));
	float *out = arena_alloc(g_n * 4);
	job6.inst = arena_alloc(sizeof(nam_a2full_t));
	job6.st = arena_alloc(sizeof(nam_a2full_state_t));
	job6.out = arena_alloc(g_n * 4);

	fb_color(C_GREEN);
	fb_puts("CPU0 (KRYO SILVER / A55)\n");
	fb_color(C_WHITE);
	unsigned mhz0 = measure_mhz();
	const int blocks[3] = { 48, 16, 1 };
	for (int b = 0; b < 3; b++) {
		struct result r;
		run_test(inst, st, out, blocks[b], &r);
		print_result("CPU0", blocks[b], &r, mhz0);
	}

	fb_color(C_GREEN);
	fb_puts("\nCPU6 (KRYO GOLD / A76)\n");
	fb_color(C_WHITE);
	int64_t rc = smc4(PSCI_CPU_ON, 0x600, (uint64_t)secondary_entry, 6);
	uint64_t t0 = ticks();
	while (rc == 0 && !job6.state && ticks() - t0 < 60 * tick_hz())
		;
	if (rc != 0)
		kprintf("CPU6 CPU_ON FAILED %ld\n", rc);
	else if (!job6.state)
		kprintf("CPU6 NO RESULT IN 60 S (PSCI STATE %ld)\n", smc4(PSCI_AFFINITY_INFO, 0x600, 0, 0));
	else
		print_result("CPU6", 48, &job6.r, job6.mhz);

	fb_color(C_GREEN);
	fb_puts("\nDONE. PLEASE PHOTOGRAPH THIS SCREEN.\n");
	halt_for_fastboot();
}
