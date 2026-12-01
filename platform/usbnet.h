#pragma once
#include <stdint.h>

struct usbnet_stats {
	uint32_t events, resets, connects, speed, rx_frames, tx_frames, errors;
	uint64_t log_bytes;
};

int usbnet_start(void);		/* 0 = running; MMU off or DWC3/QSCRATCH Device-mapped */
void usbnet_poll(void);		/* handle controller events and send pending log bytes; no-op before start */
int usbnet_ready(void);		/* configured, data interface up, PC seen */
void usbnet_flush(unsigned ms);
int usbnet_reboot_requested(void);	/* the PC sent "reboot-fastboot" to UDP port 5141 */
const struct usbnet_stats *usbnet_stats(void);

/* The console log ring (platform/fb.c) that usbnet sends. */
uint32_t log_read(uint64_t *pos, char *out, uint32_t max);
int log_pending(uint64_t pos);
