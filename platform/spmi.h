#pragma once
#include <stdint.h>

#define SPMI_PON_SOFT_RB_SPARE	0x088fu	/* PM6150 (SID 0) PON base 0x800 + 0x8f */

int spmi_init(void);
int spmi_read(unsigned sid, unsigned addr, uint8_t *out);
int spmi_write(unsigned sid, unsigned addr, uint8_t val);	/* whitelisted registers only */
