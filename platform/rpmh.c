/*
 * Minimal RPMh client: command-DB lookup and one ACTIVE (AMC) write request with polled completion on the apps
 * RSC DRV2 of sweet. Register layout and sequence follow ios-sweet's sweet_rpmh.c (OBSERVED working on sweet),
 * which follows Linux drivers/soc/qcom/rpmh-rsc.c (pre-v3 layout). Never touches a TCS that is not idle and empty.
 */
#include "rpmh.h"
#include "sys.h"

#define RSC_PA		0x18220000UL
#define TCS_PA		0x18220d00UL
#define DICT_PA		0x0c3f000cUL	/* cmd-db locator in AOP msg RAM: pa, size */
#define DRV		2u
#define ACTIVE_N	2u
#define TCS_STRIDE	0x2a0u
#define CMD_STRIDE	0x14u
#define IRQ_EN		0x00u
#define IRQ_STATUS	0x04u
#define IRQ_CLEAR	0x08u
#define T_WAIT		0x10u
#define T_CONTROL	0x14u
#define T_STATUS	0x18u
#define T_ENABLE	0x1cu
#define C_MSGID		0x30u
#define C_ADDR		0x34u
#define C_DATA		0x38u
#define C_STATUS	0x3cu
#define AMC_EN		(1u << 16)
#define TRIGGER		(1u << 24)
#define ISSUED		(1u << 8)
#define COMPLETE	(1u << 16)
#define WRITE_ACK	(8u | (1u << 8) | (1u << 16))
#define DB_MAGIC	0x0c0330dbu
#define DB_HEADER	144u
#define DB_ENTRY	24u

static uint64_t db;
static uint32_t db_size, ncpt;

static uint32_t tr(uint32_t off) { return rd32(TCS_PA + off); }
static int tw(uint32_t off, uint32_t v)
{
	dsb();
	wr32(TCS_PA + off, v);
	dsb();
	for (int i = 0; i < 1000; i++)
		if (tr(off) == v)
			return 0;
	return -1;
}

static uint16_t db16(uint32_t off) { return (uint16_t)(rd32(db + (off & ~3u)) >> (8 * (off & 3u))); }

int rpmh_init(struct rpmh_info *info)
{
	uint32_t id = rd32(RSC_PA), config = rd32(RSC_PA + 0x0c);
	unsigned major = (id >> 16) & 0xff, count = (config >> (6 * DRV)) & 0x3f;
	ncpt = (config >> 27) & 0x1f;
	info->rsc_id = id;
	info->tcs_count = count;
	info->cmds_per_tcs = ncpt;
	if ((major != 1 && major != 2) || config == 0xffffffffu || count < 8 || ncpt < 3 || ncpt > 16)
		return -1;
	uint32_t pa = rd32(DICT_PA), size = rd32(DICT_PA + 4);
	info->db_pa = pa;
	info->db_size = size;
	if (pa < 0x80000000u || (pa & 3) || size < DB_HEADER || size > 0x100000u)
		return -2;
	db = pa;
	db_size = size;
	if (rd32(db + 4) != DB_MAGIC)
		return -3;
	return 0;
}

int rpmh_lookup(const char *name, uint32_t *addr, uint32_t *aux_off, uint32_t *aux_len)
{
	uint32_t key[2] = { 0, 0 };
	for (unsigned i = 0; i < 8 && name[i]; i++)
		key[i / 4] |= (uint32_t)(uint8_t)name[i] << (8 * (i % 4));
	for (unsigned s = 0; s < 8; s++) {
		uint32_t h = 8 + 16 * s;
		unsigned slave = db16(h);
		uint32_t entries = DB_HEADER + db16(h + 2), data = DB_HEADER + db16(h + 4);
		unsigned count = db16(h + 6);
		if (slave < 3 || slave > 5 || entries + count * DB_ENTRY > db_size)
			continue;
		for (unsigned e = 0; e < count; e++) {
			uint32_t ent = entries + e * DB_ENTRY;
			if (rd32(db + ent) != key[0] || rd32(db + ent + 4) != key[1])
				continue;
			*addr = rd32(db + ent + 16);
			*aux_len = db16(ent + 20);
			*aux_off = data + db16(ent + 22);
			return 0;
		}
	}
	return -1;
}

/* ARC: highest level index whose aux value is non-zero (as ios-sweet's ADSP proxy vote). */
int rpmh_arc_top(const char *name, uint32_t *addr, unsigned *top, unsigned *nlevels)
{
	uint32_t a, off, len;
	if (rpmh_lookup(name, &a, &off, &len))
		return -1;
	*addr = a;
	*top = 0;
	*nlevels = len / 2;
	for (unsigned i = 0; i < len / 2 && i < 16; i++)
		if (db16(off + 2 * i))
			*top = i;
	return 0;
}

static int tcs_free(unsigned t)
{
	uint32_t b = t * TCS_STRIDE;
	uint32_t st = tr(b + T_STATUS);
	return st != 0 && st != 0xffffffffu && tr(b + T_CONTROL) == 0 && tr(b + T_ENABLE) == 0 &&
	       tr(b + T_WAIT) == 0 && !(tr(IRQ_STATUS) & (1u << t));
}

int rpmh_write(uint32_t addr, uint32_t value, unsigned timeout_ms)
{
	int chosen = -1;
	for (unsigned t = 0; t < ACTIVE_N && chosen < 0; t++)
		if (tcs_free(t))
			chosen = (int)t;
	if (chosen < 0)
		return -1;			/* inherited state untouched */
	unsigned t = (unsigned)chosen;
	uint32_t b = t * TCS_STRIDE, bit = 1u << t, irq_en = tr(IRQ_EN);
	if (tw(IRQ_EN, irq_en & ~bit))
		return -2;
	if (tw(b + C_MSGID, WRITE_ACK) || tw(b + C_ADDR, addr) || tw(b + C_DATA, value) || tw(b + T_WAIT, 1) ||
	    tw(b + T_ENABLE, 1) || tw(b + T_CONTROL, 0) || tw(b + T_CONTROL, AMC_EN))
		return -3;
	wr32(TCS_PA + IRQ_CLEAR, bit);
	if (tw(IRQ_EN, tr(IRQ_EN) | bit))
		return -4;
	dsb();
	wr32(TCS_PA + b + T_CONTROL, AMC_EN | TRIGGER);
	uint64_t t0 = ticks();
	int done = 0;
	while (ms_since(t0) < timeout_ms) {
		uint32_t st = tr(b + C_STATUS), idle = tr(b + T_STATUS);
		if ((tr(IRQ_STATUS) & bit) && idle && idle != 0xffffffffu && (st & (ISSUED | COMPLETE)) == (ISSUED | COMPLETE)) {
			done = 1;
			break;
		}
	}
	if (!done) {
		tw(IRQ_EN, tr(IRQ_EN) & ~bit);	/* quarantine: no reset/retry of an uncertain request */
		return -5;
	}
	if (tw(IRQ_EN, tr(IRQ_EN) & ~bit) || tw(b + T_CONTROL, AMC_EN) || tw(b + T_CONTROL, 0) || tw(b + T_ENABLE, 0) ||
	    tw(b + T_WAIT, 0))
		return -6;
	wr32(TCS_PA + IRQ_CLEAR, bit);
	tw(IRQ_EN, (tr(IRQ_EN) & ~bit) | (irq_en & bit));
	return 0;
}
