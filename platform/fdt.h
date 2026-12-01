#pragma once
#include <stdint.h>

#define FDT_MAGIC 0xd00dfeedU

static inline uint32_t be32(const void *p)
{
	const uint8_t *b = p;
	return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

/* Called for every property with the node's full path ("/" for the root). Return non-zero to stop. */
typedef int (*fdt_prop_fn)(const char *path, const char *name, const uint8_t *val, uint32_t len, void *ctx);

/* 0 on a complete walk, 1 if stopped by the callback, negative on a malformed blob. */
int fdt_walk(const void *fdt, fdt_prop_fn fn, void *ctx);
