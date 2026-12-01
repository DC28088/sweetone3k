#include "sys.h"
#include "fb.h"

#define IMEM_RESTART_REASON	0x146aa65cUL	/* qcom,msm-imem restart_reason@65c (sweet) */
#define RESTART_BOOTLOADER	0x77665500U
#define PS_HOLD			0x0c264000UL

extern void usbnet_poll(void);
extern void usbnet_flush(unsigned ms);

void delay_ms(unsigned ms)
{
	uint64_t end = ticks() + tick_hz() / 1000 * ms;
	while (ticks() < end)
		usbnet_poll();
}

void reboot_to_fastboot(void)
{
	wr32(IMEM_RESTART_REASON, RESTART_BOOTLOADER);
	dsb();
	smc4(PSCI_SYSTEM_RESET, 0, 0, 0);
	wr32(PS_HOLD, 0);
	for (;;)
		__asm__ volatile("wfe");
}

/*
 * OBSERVED 2026-12-01 (M3 boot): IMEM restart_reason + PSCI SYSTEM_RESET alone rebooted into Android, not fastboot.
 * ios-sweet's working reboot also writes the PM6150 PON spare register over SPMI; until we have SPMI, stay on screen.
 */
void halt_for_fastboot(void)
{
	fb_color(C_YELLOW);
	fb_puts("HOLD POWER + VOL-DOWN FOR FASTBOOT\n");
	for (;;)
		usbnet_poll();	/* keep the USB log alive (no-op without USB) */
}

void exception(uint64_t type, uint64_t esr, uint64_t elr, uint64_t far, uint64_t spsr, uint64_t mpidr)
{
	fb_color(C_RED);
	kprintf("\n\nEXCEPTION TYPE %u ON MPIDR %lx\nESR %lx ELR %lx\nFAR %lx SPSR %lx\n", (unsigned)type, mpidr,
		esr, elr, far, spsr);
	halt_for_fastboot();
}
