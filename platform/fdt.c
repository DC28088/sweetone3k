/* Minimal read-only flattened device tree walker (DTSpec v0.4 structure block). */
#include "fdt.h"

#define TOK_BEGIN 1
#define TOK_END   2
#define TOK_PROP  3
#define TOK_NOP   4
#define TOK_DONE  9

int fdt_walk(const void *fdt, fdt_prop_fn fn, void *ctx)
{
	const uint8_t *b = fdt;
	if (be32(b) != FDT_MAGIC)
		return -1;
	uint32_t total = be32(b + 4), off_struct = be32(b + 8), off_strings = be32(b + 12);
	uint32_t size_struct = be32(b + 36);
	if (off_struct >= total || off_strings >= total)
		return -2;
	const uint8_t *p = b + off_struct, *end = p + size_struct;
	char path[256];
	unsigned depth = 0, plen = 0, stack[32];
	path[0] = 0;
	while (p + 4 <= end) {
		uint32_t tok = be32(p);
		p += 4;
		if (tok == TOK_BEGIN) {
			const char *name = (const char *)p;
			unsigned n = 0;
			while (p + n < end && name[n])
				n++;
			if (depth >= 32)
				return -3;
			stack[depth++] = plen;
			if (depth > 1 && plen + 1 + n < sizeof(path)) {
				path[plen++] = '/';
				for (unsigned i = 0; i < n; i++)
					path[plen++] = name[i];
			}
			path[plen] = 0;
			p += (n + 1 + 3) & ~3u;
		} else if (tok == TOK_END) {
			if (!depth)
				return -4;
			plen = stack[--depth];
			path[plen] = 0;
		} else if (tok == TOK_PROP) {
			uint32_t len = be32(p), nameoff = be32(p + 4);
			p += 8;
			const char *name = (const char *)(b + off_strings + nameoff);
			if (fn(plen ? path : "/", name, p, len, ctx))
				return 1;
			p += (len + 3) & ~3u;
		} else if (tok == TOK_NOP) {
			continue;
		} else if (tok == TOK_DONE) {
			return 0;
		} else {
			return -5;
		}
	}
	return -6;
}
