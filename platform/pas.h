#pragma once
#include <stdint.h>
#include "payload.h"

struct pas_args {
	unsigned pas;			/* PAS id: 1 = ADSP */
	const uint8_t *payload;		/* payload holding base.mdt and base.bNN */
	const char *base;		/* "adsp" */
	uint64_t region, region_size;	/* reserved-memory carve-out for the image */
	uint64_t meta_pa;		/* scratch DMA memory for the metadata (4 KB aligned) */
	const char *qmp_name;		/* AOP load_state name, or 0 */
};

struct pas_report {
	int step;			/* 10 = complete; otherwise the step that failed */
	unsigned phnum, segments, bad_segment;
	int hash_index, relocatable;
	uint32_t meta_len;
	uint64_t bytes, copy_ms, auth_ms;
	int64_t rc_init, rc_setup, rc_auth;
	uint64_t r1_init, r1_setup, r1_auth;
	int rc_qmp;
};

int pas_load(const struct pas_args *a, struct pas_report *rep);
