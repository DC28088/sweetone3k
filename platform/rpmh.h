#pragma once
#include <stdint.h>

struct rpmh_info {
	uint32_t rsc_id, tcs_count, cmds_per_tcs, db_pa, db_size;
};

int rpmh_init(struct rpmh_info *info);						/* 0 = usable */
int rpmh_lookup(const char *name, uint32_t *addr, uint32_t *aux_off, uint32_t *aux_len);
int rpmh_arc_top(const char *name, uint32_t *addr, unsigned *top, unsigned *nlevels);
int rpmh_write(uint32_t addr, uint32_t value, unsigned timeout_ms);		/* one ACTIVE write with ack */
