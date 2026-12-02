#pragma once
#include <stdint.h>

/*
 * sweet's touchscreen: Goodix GT9896 ("Yellowstone" protocol) at I2C 0x5d on QUP wrapper 1 SE1 ("SE7",
 * 0x00a84000, pins 6 SDA / 7 SCL), reset GPIO 8, IRQ GPIO 9 (low = report pending), digital enable GPIO 90,
 * analog rail L11C (RPMh "ldoc11", 3.2 V). Port of ios-sweet's bsd/dev/sweet_touch.c (OBSERVED working there,
 * including its own power-up and reset), polled, FIFO-mode GENI I2C at 100 kHz. MMU off (Device accesses).
 * The caller votes L11C (RPMh) between touch_prepare() and touch_start().
 */
#define TOUCH_W		1080
#define TOUCH_H		2400
#define TOUCH_MAXP	10

struct touch_info {
	uint32_t se_fw, se_hw_tx, se_hw_rx, gcc_vote, rcg, rcg_cfg;
	uint8_t pid[4], fw[4];
	int stage, err;			/* last stage reached / its error */
};

struct touch_point {
	uint8_t id;
	uint16_t x, y;
};

int touch_prepare(struct touch_info *ti);	/* clocks, I2C engine, IRQ input, reset held low; 0 = ok */
int touch_start(struct touch_info *ti);		/* after L11C is on: enable, reset pulse, product id; 0 = GT9896 */
/* One poll: reads a frame if the IRQ line says one is pending (or every 10th call while fingers are down).
 * Returns the number of fingers down now (into p), or < 0 on a bus/protocol error (contacts kept). */
int touch_poll(struct touch_point *p, int max);

struct touch_stats {
	uint32_t frames, errors, nacks, timeouts, bad_sum, aborts;
};
const struct touch_stats *touch_stats(void);
