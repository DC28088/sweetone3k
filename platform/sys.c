#include "sys.h"
#include "fb.h"
#include "spmi.h"
#include "usbnet.h"

#define IMEM_RESTART_REASON	0x146aa65cUL	/* qcom,msm-imem restart_reason@65c (sweet) */
#define RESTART_BOOTLOADER	0x77665500U

void delay_ms(unsigned ms)
{
	uint64_t end = ticks() + tick_hz() / 1000 * ms;
	while (ticks() < end)
		usbnet_poll();
}

/*
 * Reboot into ABL fastboot, as ios-sweet's working `sweetreboot fastboot` (sweet_reboot.c): PM6150 PON_SOFT_RB_SPARE
 * (0x88f, GEN2 reason shift 1, bootloader = 2) read-modify-write over SPMI, IMEM restart_reason = 0x77665500, then
 * PSCI SYSTEM_RESET (no PS_HOLD on sweet). The IMEM word alone was not enough (OBSERVED 2026-12-01: Android booted).
 * Needs the MMU off (or the SPMI/IMEM blocks mapped).
 */
void reboot_to_fastboot(void)
{
	if (rsr(sctlr_el1) & 1) {
		fb_color(C_RED);
		fb_puts("REBOOT: NOT WITH THE MMU ON (YET); HOLD POWER + VOL-DOWN\n");
		for (;;)
			__asm__ volatile("wfe");
	}
	uint8_t old = 0xff, back = 0xff, upd = 0;
	int ri = spmi_init(), rr = -99, rw = -99;
	if (!ri)
		rr = spmi_read(0, SPMI_PON_SOFT_RB_SPARE, &old);
	if (!rr) {
		upd = (uint8_t)((old & 0x01) | (2u << 1));
		rw = spmi_write(0, SPMI_PON_SOFT_RB_SPARE, upd);
		spmi_read(0, SPMI_PON_SOFT_RB_SPARE, &back);
	}
	wr32(IMEM_RESTART_REASON, RESTART_BOOTLOADER);
	dsb();
	fb_color(C_YELLOW);
	kprintf("REBOOT TO FASTBOOT: PON SPARE %x -> %x (READ BACK %x; RC %d %d %d), IMEM %x\n", old, upd, back, ri,
		rr, rw, rd32(IMEM_RESTART_REASON));
	usbnet_flush(300);
	delay_ms(50);
	smc4(PSCI_SYSTEM_RESET, 0, 0, 0);
	for (;;)
		__asm__ volatile("wfe");
}

/* Wait at the end of a test: keep the USB log alive; reboot to fastboot when the PC asks (tools/usblog.py). */
void halt_for_fastboot(void)
{
	fb_color(C_YELLOW);
	fb_puts("HOLD POWER + VOL-DOWN FOR FASTBOOT (OR USB REBOOT COMMAND)\n");
	for (;;) {
		usbnet_poll();
		if (usbnet_reboot_requested())
			reboot_to_fastboot();
	}
}

/* An app can switch hardware off here (e.g. VBUS) before an exception halts the core. */
__attribute__((weak)) void app_emergency(void)
{
}

void exception(uint64_t type, uint64_t esr, uint64_t elr, uint64_t far, uint64_t spsr, uint64_t mpidr)
{
	app_emergency();
	fb_color(C_RED);
	kprintf("\n\nEXCEPTION TYPE %u ON MPIDR %lx\nESR %lx ELR %lx\nFAR %lx SPSR %lx\n", (unsigned)type, mpidr,
		esr, elr, far, spsr);
	halt_for_fastboot();
}
