#include "mmu.h"
#include "sys.h"

#define ATTR_DEV	0
#define ATTR_WB		1
#define ATTR_NC		2
#define MAIR_VAL	0x44ff00UL		/* attr0 Device-nGnRnE, attr1 Normal WB RW-alloc, attr2 Normal NC */

#define D_BLOCK		1UL
#define D_TABLE		3UL
#define AF		(1UL << 10)
#define SH_INNER	(3UL << 8)
#define PXN		(1UL << 53)
#define UXN		(1UL << 54)
#define ATTR(i)		((uint64_t)(i) << 2)

#define FB_PA		0x9c000000UL
#define FB_SIZE		0x1700000UL
#define LOW_GB		0x80000000UL		/* L1 index 2: 0x8000_0000 .. 0xbfff_ffff */

uint64_t mmu_l1[64] __attribute__((aligned(4096)));
volatile uint32_t mmu_secondaries;
#define l1 mmu_l1
static uint64_t l2_low[512] __attribute__((aligned(4096)));

/* TCR: T0SZ 28, IRGN0/ORGN0 WB-WA, SH0 inner, TG0 4K, EPD1 (no TTBR1 walks), IPS 40-bit (PARange 2 on sweet). */
#define TCR_VAL		(28UL | (1UL << 8) | (1UL << 10) | (3UL << 12) | (0UL << 14) | (1UL << 23) | (2UL << 32))

int mmu_build(uint64_t image_start, uint64_t image_end)
{
	if (image_start < LOW_GB || image_end > LOW_GB + 0x40000000UL)
		return -1;
	uint64_t blk0 = (image_start - LOW_GB) >> 21, blk1 = (image_end - 1 - LOW_GB) >> 21;
	if (blk0 != blk1)
		return -2;			/* the image must sit in one 2 MB block */
	for (unsigned i = 0; i < 512; i++)
		l2_low[i] = 0;
	for (unsigned i = 0; i < 64; i++)
		l1[i] = 0;
	l2_low[blk0] = (LOW_GB + (blk0 << 21)) | D_BLOCK | AF | SH_INNER | ATTR(ATTR_WB) | UXN;
	for (uint64_t pa = FB_PA; pa < FB_PA + FB_SIZE; pa += 0x200000)
		l2_low[(pa - LOW_GB) >> 21] = pa | D_BLOCK | AF | SH_INNER | ATTR(ATTR_NC) | PXN | UXN;
	l1[2] = (uint64_t)l2_low | D_TABLE;
	/* Secondaries enable the same map in boot/start.S (keep TCR_VAL/MAIR_VAL in sync there). Written with the MMU
	   off, so it is in memory when a secondary reads it with its caches still off. */
	mmu_secondaries = 1;
	for (uint64_t gb = 0; gb < ARENA_SIZE >> 30; gb++)
		l1[(ARENA_BASE >> 30) + gb] =
			(ARENA_BASE + (gb << 30)) | D_BLOCK | AF | SH_INNER | ATTR(ATTR_WB) | PXN | UXN;
	dsb();
	return 0;
}

void dcache_inval_range(uint64_t start, uint64_t size)
{
	for (uint64_t a = start & ~63UL; a < start + size; a += 64)
		__asm__ volatile("dc ivac, %0" : : "r"(a) : "memory");
	dsb();
}

void mmu_enable(void)
{
	wsr(mair_el1, MAIR_VAL);
	wsr(tcr_el1, TCR_VAL);
	wsr(ttbr0_el1, (uint64_t)l1);
	isb();
	__asm__ volatile("tlbi vmalle1\n\tdsb nsh\n\tic iallu\n\tdsb nsh" ::: "memory");
	isb();
	uint64_t sctlr = rsr(sctlr_el1);
	sctlr |= (1UL << 0) | (1UL << 2) | (1UL << 12);	/* M, C, I */
	wsr(sctlr_el1, sctlr);
	isb();
}

/*
 * Tables for ONE core that runs with its MMU on while the others keep theirs off (the passthru engine core):
 * the image's 2 MB blocks Normal WB (code + read-only data; that core must not write there: the image holds the
 * other cores' uncached DMA buffers and variables), ENG_WB_PA's GB Normal WB (that core's private data and stack)
 * and ENG_NC_PA's GB Normal non-cacheable (data shared with the MMU-off cores). Nothing else is mapped. Returns
 * the TTBR0 value, 0 on a bad layout. The values match mmu_run_on() (MAIR 0x44ff00, TCR 0x20080351c).
 */
static uint64_t eng_l1[64] __attribute__((aligned(4096)));
static uint64_t eng_l2[512] __attribute__((aligned(4096)));

uint64_t mmu_build_engine(uint64_t image_start, uint64_t image_end)
{
	if (image_start < LOW_GB || image_end > LOW_GB + 0x40000000UL || image_end <= image_start)
		return 0;
	for (unsigned i = 0; i < 512; i++)
		eng_l2[i] = 0;
	for (unsigned i = 0; i < 64; i++)
		eng_l1[i] = 0;
	for (uint64_t b = (image_start - LOW_GB) >> 21; b <= (image_end - 1 - LOW_GB) >> 21; b++)
		eng_l2[b] = (LOW_GB + (b << 21)) | D_BLOCK | AF | SH_INNER | ATTR(ATTR_WB) | UXN;
	eng_l1[2] = (uint64_t)eng_l2 | D_TABLE;
	eng_l1[ENG_WB_PA >> 30] = ENG_WB_PA | D_BLOCK | AF | SH_INNER | ATTR(ATTR_WB) | PXN | UXN;
	eng_l1[ENG_NC_PA >> 30] = ENG_NC_PA | D_BLOCK | AF | (2UL << 8) | ATTR(ATTR_NC) | PXN | UXN;
	dsb();
	return (uint64_t)eng_l1;
}
