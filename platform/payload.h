#pragma once
#include <stdint.h>
#include <stddef.h>

/* The payload built by tools/mkpayload.py (the boot image's ramdisk, copied into the arena). */
struct payload_file {
	const uint8_t *data;
	uint64_t size;
};

int payload_check(const uint8_t *p, uint64_t size);		/* number of files, or negative */
int payload_find(const uint8_t *p, const char *name, struct payload_file *out);	/* 0 if found */
