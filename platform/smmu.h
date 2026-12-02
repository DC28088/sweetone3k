#pragma once
#include <stdint.h>

/*
 * Apps SMMU (SMMUv2 at 0x15000000) stream for the audio DSP, so the ADSP can read buffers in our RAM.
 * Port of ios-sweet's xnu/patches/0206 sm_translate/sm_route (itself after ios-flame adspboot smmu.c, MIT),
 * OBSERVED working on sweet for SID 0x1b21 (msm-audio-ion) with IOVA 0xa0000000 | alias 1<<32.
 * Before any access the caller must hold the BCM votes SN15 + CN0 (ios-sweet 0149: without them the first
 * SMMU read stalls the CPU). MMU off: every access is a Device access, the tables are plain RAM.
 */

struct smmu_info {
	uint32_t scr0, id0, id1;
	unsigned nsmr, ncb, npage;
};

struct smmu_map {
	uint16_t sid;
	uint64_t iova, alias, pa, len;		/* one 2 MB block below 4 GB, 4 KB aligned; alias a whole-GB offset */
	uint64_t tables_pa;			/* 3 zeroed, 4 KB aligned pages for L1/L2/L3 */
	int cb, smr;				/* out */
	uint32_t smr_val, s2cr_val;		/* out: read back */
};

int smmu_probe(struct smmu_info *in);		/* 0 = geometry as expected (4 KB pages, sane counts) */
int smmu_map_adsp(struct smmu_map *m);		/* 0 = bank programmed, read back and SID routed */
int smmu_fault(int cb, uint32_t *fsr, uint64_t *far, uint32_t *fsynr0);
