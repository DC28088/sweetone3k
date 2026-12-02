#pragma once
#include <stdint.h>

/*
 * EL1 stage-1 identity map, 4 KB granule, 36-bit VA (T0SZ 28, walk from level 1).
 *   - the 2 MB block holding our image: Normal write-back (executable)
 *   - ABL's splash framebuffer 0x9c000000 + 0x1700000: Normal non-cacheable
 *   - the upper DDR bank 0x1_0000_0000 .. 0x1_bfff_ffff (3 GiB, no carve-outs): Normal write-back, execute-never
 *   - everything else unmapped: no speculative access to XPU-protected carve-outs
 */
#define ARENA_BASE	0x100000000UL
#define ARENA_SIZE	0xc0000000UL

extern volatile uint32_t mmu_secondaries;	/* 1: secondaries turn the MMU on in start.S */
int mmu_build(uint64_t image_start, uint64_t image_end);	/* primary, MMU off; 0 or negative error */
void mmu_enable(void);						/* each core, after mmu_build */
void dcache_inval_range(uint64_t start, uint64_t size);		/* by VA (= PA), to the point of coherency */

/* One-core map for the passthru engine core (see mmu.c): its private WB GB and the shared non-cacheable GB. */
#define ENG_WB_PA	0x100000000UL
#define ENG_NC_PA	0x140000000UL
uint64_t mmu_build_engine(uint64_t image_start, uint64_t image_end);
