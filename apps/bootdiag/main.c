/*
 * M3 bootdiag: proves the standalone boot path and prints what the runtime will depend on.
 * Read-only: system registers, the live FDT, PSCI queries, a PMU cycle count, PSCI CPU_ON/CPU_OFF of the
 * secondaries. The only writes are to the framebuffer. It stays on screen until POWER + VOL-DOWN.
 * Privacy: the FDT's serial number and the kernel command line are never printed (only its length).
 */
#include "../../platform/sys.h"
#include "../../platform/fb.h"
#include "../../platform/fdt.h"

#ifndef BUILD_ID
#define BUILD_ID "unknown"
#endif

extern char _head[], secondary_entry[];

struct mbox {
	volatile uint64_t mpidr, midr, el, cycles, span, state;
};
static struct mbox mbox[8];
static volatile int pmu_ok;

static int starts(const char *s, const char *p)
{
	while (*p)
		if (*s++ != *p++)
			return 0;
	return 1;
}

static int contains(const char *s, const char *p)
{
	for (; *s; s++)
		if (starts(s, p))
			return 1;
	return 0;
}

static const char *core_name(uint64_t midr)
{
	unsigned impl = (midr >> 24) & 0xff, part = (midr >> 4) & 0xfff;
	if (impl == 0x41 && part == 0xd05)
		return "CORTEX-A55";
	if (impl == 0x41 && part == 0xd0b)
		return "CORTEX-A76";
	if (impl == 0x51 && part == 0x805)
		return "KRYO SILVER (A55)";
	if (impl == 0x51 && part == 0x804)
		return "KRYO GOLD (A76)";
	return "UNKNOWN";
}

static void print_str_prop(const uint8_t *v, uint32_t len)
{
	for (uint32_t i = 0; i < len && i < 40 && v[i]; i++)
		fb_putc((char)v[i]);
}

static uint64_t cells(const uint8_t *v, unsigned n)
{
	uint64_t x = 0;
	for (unsigned i = 0; i < n; i++)
		x = x << 32 | be32(v + 4 * i);
	return x;
}

struct fdt_ctx {
	unsigned ncpu, nres;
};

static int fdt_cb(const char *path, const char *name, const uint8_t *v, uint32_t len, void *vctx)
{
	struct fdt_ctx *c = vctx;
	if (path[0] == '/' && path[1] == 0 && starts(name, "model") && name[5] == 0) {
		fb_puts("MODEL: ");
		print_str_prop(v, len);
		fb_putc('\n');
	} else if (starts(path, "/memory") && starts(name, "reg") && name[3] == 0) {
		for (uint32_t o = 0; o + 16 <= len; o += 16)
			kprintf("MEMORY: %lx + %lx\n", cells(v + o, 2), cells(v + o + 8, 2));
	} else if (starts(path, "/reserved-memory/") && starts(name, "reg") && name[3] == 0 && len >= 16 &&
		   (contains(path, "splash") || contains(path, "adsp") || contains(path, "audio"))) {
		kprintf("RSV %s\n     %lx + %lx\n", path + 17, cells(v, 2), cells(v + 8, 2));
		c->nres++;
	} else if (starts(path, "/chosen") && path[7] == 0) {
		if (starts(name, "bootargs"))
			kprintf("CHOSEN BOOTARGS: %u BYTES (NOT SHOWN)\n", len);
		else if (starts(name, "linux,initrd-"))
			kprintf("CHOSEN %s: %lx\n", name + 6, len == 8 ? cells(v, 2) : cells(v, 1));
	} else if (starts(path, "/psci") && (starts(name, "method") || starts(name, "compatible"))) {
		kprintf("PSCI %s: ", name);
		print_str_prop(v, len);
		fb_putc('\n');
	} else if (starts(path, "/cpus/cpu@") && !contains(path + 6, "/") && starts(name, "compatible")) {
		kprintf("%s: ", path + 6);
		print_str_prop(v, len);
		fb_putc('\n');
		c->ncpu++;
	}
	return 0;
}

static void pmu_measure(uint64_t span_ticks, uint64_t *cycles, uint64_t *span)
{
	wsr(pmccfiltr_el0, 0);
	wsr(pmcntenset_el0, 1UL << 31);
	uint64_t pmcr = rsr(pmcr_el0);
	wsr(pmcr_el0, (pmcr & ~8UL) | 1 | 4);	/* E, reset cycle counter, no /64 divider */
	isb();
	uint64_t c0 = rsr(pmccntr_el0), t0 = ticks();
	while (ticks() - t0 < span_ticks)
		;
	uint64_t c1 = rsr(pmccntr_el0), t1 = ticks();
	*cycles = (c1 - c0) & 0xffffffffUL;
	*span = t1 - t0;
}

static unsigned mhz(uint64_t cycles, uint64_t span)
{
	return span ? (unsigned)(cycles * tick_hz() / span / 1000000) : 0;
}

void secondary_main(uint64_t idx)
{
	struct mbox *m = &mbox[idx & 7];
	m->mpidr = rsr(mpidr_el1);
	m->midr = rsr(midr_el1);
	m->el = rsr(currentel) >> 2;
	if (pmu_ok) {
		uint64_t cyc, span;
		pmu_measure(tick_hz() / 100, &cyc, &span);
		m->cycles = cyc;
		m->span = span;
	}
	dsb();
	m->state = 1;
	dsb();
	/* Parked, not CPU_OFF (third boot: cpu7 stayed ON_PENDING after cpu6 had turned off). */
	for (;;)
		__asm__ volatile("wfe");
}

void main(uint64_t dtb)
{
	fb_clear(C_BLACK);
	fb_color(C_GREEN);
	kprintf("SWEETONE3K BOOTDIAG (M3)  BUILD %s\n\n", BUILD_ID);
	fb_color(C_WHITE);

	uint64_t midr = rsr(midr_el1);
	kprintf("EL%u  IMAGE AT %lx  DTB AT %lx\n", (unsigned)(rsr(currentel) >> 2), (uint64_t)_head, dtb);
	kprintf("MIDR %lx %s\n", midr, core_name(midr));
	kprintf("MPIDR %lx  REVIDR %lx\n", rsr(mpidr_el1), rsr(revidr_el1));
	kprintf("SCTLR_EL1 %lx\n", rsr(sctlr_el1));
	kprintf("PFR0 %lx\nISAR0 %lx\nMMFR0 %lx\n", rsr(id_aa64pfr0_el1), rsr(id_aa64isar0_el1),
		rsr(id_aa64mmfr0_el1));
	kprintf("CNTFRQ %lu HZ  UPTIME %lu MS\n\n", tick_hz(), ticks() / (tick_hz() / 1000));

	fb_color(C_GREEN);
	fb_puts("PSCI / SMCCC\n");
	fb_color(C_WHITE);
	int64_t pv = smc4(PSCI_VERSION, 0, 0, 0);
	kprintf("PSCI VERSION %u.%u  SMCCC %ld\n", (unsigned)(pv >> 16) & 0xffff, (unsigned)pv & 0xffff,
		smc4(SMCCC_VERSION, 0, 0, 0));
	kprintf("FEATURES: CPU_ON %ld  RESET2 %ld\n\n", smc4(PSCI_FEATURES, PSCI_CPU_ON, 0, 0),
		smc4(PSCI_FEATURES, PSCI_SYSTEM_RESET2, 0, 0));

	fb_color(C_GREEN);
	fb_puts("DEVICE TREE\n");
	fb_color(C_WHITE);
	const uint8_t *f = (const uint8_t *)dtb;
	if (be32(f) != FDT_MAGIC) {
		fb_color(C_RED);
		kprintf("NO FDT MAGIC AT %lx\n", dtb);
		fb_color(C_WHITE);
	} else {
		kprintf("FDT SIZE %u  VERSION %u\n", be32(f + 4), be32(f + 20));
		struct fdt_ctx c = { 0, 0 };
		int r = fdt_walk(f, fdt_cb, &c);
		kprintf("WALK %d  CPU NODES %u\n", r, c.ncpu);
	}

	fb_color(C_GREEN);
	fb_puts("\nCYCLE COUNTER (10 MS)\n");
	fb_color(C_WHITE);
	uint64_t cyc, span;
	pmu_measure(tick_hz() / 100, &cyc, &span);
	pmu_ok = 1;
	dsb();
	kprintf("CPU0 %lu CYCLES  = %u MHZ\n", cyc, mhz(cyc, span));

	fb_color(C_GREEN);
	fb_puts("\nSECONDARY CORES (CPU7 FIRST, PARKED)\n");
	fb_color(C_WHITE);
	/*
	 * Boot 3: cores started one at a time with CPU_OFF in between; cpu7 never answered (PSCI state 2, ON_PENDING).
	 * Boot 4 (this one): cpu7 FIRST, then cpu6, then the A55s, and every core stays parked in WFE (no CPU_OFF),
	 * as ios-sweet's XNU did when it ran all eight cores.
	 */
	uint64_t ms = tick_hz() / 1000;
	const unsigned order[7] = { 7, 6, 1, 2, 3, 4, 5 };
	for (unsigned n = 0; n < 7; n++) {
		unsigned i = order[n];
		uint64_t target = (uint64_t)i << 8;
		int64_t before = smc4(PSCI_AFFINITY_INFO, target, 0, 0);
		uint64_t t0 = ticks();
		int64_t r = smc4(PSCI_CPU_ON, target, (uint64_t)secondary_entry, i);
		while (r == 0 && !mbox[i].state && ticks() - t0 < 2000 * ms)
			;
		uint64_t t_up = ticks() - t0;
		int64_t st = smc4(PSCI_AFFINITY_INFO, target, 0, 0);
		if (r != 0) {
			kprintf("CPU%u CPU_ON FAILED %ld (STATE BEFORE %ld)\n", i, r, before);
		} else if (!mbox[i].state) {
			kprintf("CPU%u NO ANSWER IN 2 S, PSCI STATE %ld\n", i, st);
		} else {
			kprintf("CPU%u %s %u MHZ\n", i, core_name(mbox[i].midr), mhz(mbox[i].cycles, mbox[i].span));
			kprintf("  MIDR %lx MP %lx UP %lu MS STATE %ld\n", mbox[i].midr, mbox[i].mpidr, t_up / ms, st);
		}
	}

	fb_color(C_GREEN);
	fb_puts("\nDONE. PLEASE PHOTOGRAPH THIS SCREEN.\n\n");
	halt_for_fastboot();
}
