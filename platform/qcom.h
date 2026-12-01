#pragma once
#include "sys.h"

/* sweet (SM7150) shared facts, as used by ios-sweet's wland (OBSERVED working there). */
#define APCS_IPC	0x17c0000cUL	/* apss_shared + 0xc: write BIT(n) to interrupt a remote processor */
#define IPC_AOSS	0		/* AOP (QMP) */
#define IPC_ADSP_GLINK	24
#define IPC_ADSP_SMP2P	26

static inline void ipc_kick(unsigned bit)
{
	dsb();
	wr32(APCS_IPC, 1u << bit);
}

/* Wait until a 32-bit register equals want; 0 on success. */
static inline int wait_eq32(uintptr_t pa, uint32_t want, unsigned ms)
{
	uint64_t t0 = ticks();
	while (ms_since(t0) < ms)
		if (rd32(pa) == want)
			return 0;
	return -1;
}
