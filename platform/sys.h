#pragma once
#include <stdint.h>
#include <stddef.h>

#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " #r : "=r"(_v)); _v; })
#define wsr(r, v) __asm__ volatile("msr " #r ", %0" : : "r"((uint64_t)(v)))
#define isb() __asm__ volatile("isb" ::: "memory")
#define dsb() __asm__ volatile("dsb sy" ::: "memory")

/*
 * MMIO as single LDR/STR without writeback (as Linux's __raw_readl/__raw_writel). Some register blocks (the apps
 * SMMU at least) are trapped by the hypervisor at stage 2; a load with base writeback (e.g. post-indexed
 * `ldr w8, [x1], #32`, which GCC emitted for smmu_probe) has no valid instruction syndrome (ESR ISV = 0), so it
 * cannot be emulated, and the core never returned (audiodiag stage 3b runs 1-4, 2026-12-02).
 */
static inline uint32_t rd32(uintptr_t a)
{
	uint32_t v;
	__asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
	return v;
}
static inline void wr32(uintptr_t a, uint32_t v)
{
	__asm__ volatile("str %w0, [%1]" : : "rZ"(v), "r"(a) : "memory");
}

static inline uint64_t ticks(void) { isb(); return rsr(cntvct_el0); }
static inline uint64_t tick_hz(void) { return rsr(cntfrq_el0); }
void delay_ms(unsigned ms);

/* SMCCC fast call: x0..x3 in, x0 out (x4..x17 may be clobbered). */
static inline int64_t smc4(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fid, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = a3;
	__asm__ volatile("smc #0"
			 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
			 :
			 : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17",
			   "memory");
	return (int64_t)x0;
}

/* SMCCC call with x0..x5 in, x0/x1 out (Qualcomm SCM calls pass up to 4 arguments after the arginfo word). */
static inline int64_t smc6(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
			   uint64_t *r1)
{
	register uint64_t x0 __asm__("x0") = fid, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = a3,
			  x4 __asm__("x4") = a4, x5 __asm__("x5") = a5;
	__asm__ volatile("smc #0"
			 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5)
			 :
			 : "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	if (r1)
		*r1 = x1;
	return (int64_t)x0;
}

static inline uint64_t ms_since(uint64_t t0) { return (ticks() - t0) / (tick_hz() / 1000); }

#define PSCI_VERSION		0x84000000UL
#define PSCI_CPU_OFF		0x84000002UL
#define PSCI_CPU_ON		0xc4000003UL
#define PSCI_AFFINITY_INFO	0xc4000004UL
#define PSCI_SYSTEM_RESET	0x84000009UL
#define PSCI_FEATURES		0x8400000aUL
#define PSCI_SYSTEM_RESET2	0xc4000012UL
#define SMCCC_VERSION		0x80000000UL

/* Reboot into ABL fastboot (sweet facts: IMEM restart_reason and PS_HOLD, as observed in ios-sweet). */
void reboot_to_fastboot(void) __attribute__((noreturn));
/* Prints the manual-fastboot hint and parks the core (auto reboot needs the PMIC PON reason: not yet). */
void halt_for_fastboot(void) __attribute__((noreturn));
