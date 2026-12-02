#include "payload.h"

static uint32_t rd32le(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64le(const uint8_t *p) { return rd32le(p) | (uint64_t)rd32le(p + 4) << 32; }

static uint64_t g_size;

int payload_check(const uint8_t *p, uint64_t size)
{
	static const char magic[8] = { 'S', '3', 'K', 'P', 'A', 'Y', 'L', 'D' };
	if (size < 16)
		return -1;
	for (int i = 0; i < 8; i++)
		if (p[i] != (uint8_t)magic[i])
			return -2;
	if (rd32le(p + 8) != 1)
		return -3;
	uint32_t n = rd32le(p + 12);
	if (16 + 64ULL * n > size)
		return -4;
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *e = p + 16 + 64 * i;
		if (rd64le(e + 48) + rd64le(e + 56) > size)
			return -5;
	}
	g_size = size;
	return (int)n;
}

int payload_find(const uint8_t *p, const char *name, struct payload_file *out)
{
	uint32_t n = rd32le(p + 12);
	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *e = p + 16 + 64 * i;
		int k = 0;
		while (k < 48 && name[k] && e[k] == (uint8_t)name[k])
			k++;
		if (k < 48 && !name[k] && !e[k]) {
			out->data = p + rd64le(e + 48);
			out->size = rd64le(e + 56);
			return out->data + out->size <= p + g_size ? 0 : -2;
		}
	}
	return -1;
}

uint32_t payload_count(const uint8_t *p)
{
	return g_size ? rd32le(p + 12) : 0;
}

int payload_entry(const uint8_t *p, uint32_t i, const char **name, struct payload_file *out)
{
	if (i >= payload_count(p))
		return -1;
	const uint8_t *e = p + 16 + 64 * i;
	if (e[47])
		return -2;
	*name = (const char *)e;
	out->data = p + rd64le(e + 48);
	out->size = rd64le(e + 56);
	return 0;
}
