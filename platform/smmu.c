/*
 * Apps SMMU stream for the audio DSP (see smmu.h). Register layout: Arm SMMUv2 (IHI 0062), GR0 page 0,
 * GR1 page 1 (CBAR 4*n, CBA2R 0x800 + 4*n), context bank n at page (npage + n).
 */
#include "smmu.h"
#include "sys.h"

#define SM_PA		0x15000000UL
#define GR0(o)		(SM_PA + (o))
#define GR1(o)		(SM_PA + 0x1000 + (o))

static struct smmu_info g;
static uint64_t taken[2];

static uintptr_t cbase(unsigned c) { return SM_PA + ((uintptr_t)g.npage + c) * 0x1000; }

int smmu_probe(struct smmu_info *in)
{
	g.scr0 = rd32(GR0(0));
	g.id0 = rd32(GR0(0x20));
	g.id1 = rd32(GR0(0x24));
	g.nsmr = g.id0 & 0xff;
	g.ncb = g.id1 & 0xff;
	g.npage = 1u << (((g.id1 >> 28) & 7) + 1);
	*in = g;
	if ((g.id1 >> 31) || !g.nsmr || g.nsmr > 128 || !g.ncb || g.ncb > 128 ||
	    ((uint64_t)g.npage + g.ncb) * 0x1000 > 0x100000) {
		g.ncb = 0;
		return -1;
	}
	return 0;
}

/* a free bank: no valid translating SMR's S2CR points at it, CBAR 0, SCTLR.M 0, not taken by us */
static int free_cb(void)
{
	uint64_t used[2] = { taken[0], taken[1] };
	for (unsigned i = 0; i < g.nsmr; i++) {
		uint32_t smr = rd32(GR0(0x800 + 4 * i)), s2cr = rd32(GR0(0xc00 + 4 * i));
		if ((smr >> 31) && ((s2cr >> 16) & 3) == 0)
			used[(s2cr & 0xff) / 64] |= 1ull << ((s2cr & 0xff) % 64);
	}
	for (unsigned c = 0; c < g.ncb; c++) {
		if ((used[c / 64] >> (c % 64)) & 1)
			continue;
		if (rd32(GR1(4 * c)) != 0 || (rd32(cbase(c)) & 1))
			continue;
		taken[c / 64] |= 1ull << (c % 64);
		return (int)c;
	}
	return -1;
}

static void wait_sync(uintptr_t sync, uintptr_t status)
{
	wr32(sync, 0);
	dsb();
	uint64_t t0 = ticks();
	while ((rd32(status) & 1) && ms_since(t0) < 100)
		;
}

static int route(struct smmu_map *m)
{
	uint32_t want = (1u << 31) | (m->sid & 0x7fff);	/* exact SID, mask 0 */
	int slot = -1;
	for (unsigned i = 0; i < g.nsmr && slot < 0; i++)
		if ((rd32(GR0(0x800 + 4 * i)) & 0x80007fffu) == want)
			slot = (int)i;			/* reuse an SMR already matching this SID */
	for (unsigned i = 0; i < g.nsmr && slot < 0; i++) {
		if (rd32(GR0(0x800 + 4 * i)) >> 31)
			continue;
		wr32(GR0(0xc00 + 4 * i), (uint32_t)m->cb);
		wr32(GR0(0x800 + 4 * i), want);
		dsb();
		if (rd32(GR0(0x800 + 4 * i)) == want && (rd32(GR0(0xc00 + 4 * i)) & 0xff) == (uint32_t)m->cb)
			slot = (int)i;
		else
			wr32(GR0(0x800 + 4 * i), 0);	/* refused (owned elsewhere): clear, try the next */
	}
	if (slot < 0)
		return -1;
	wr32(GR0(0xc00 + 4 * slot), (uint32_t)m->cb);	/* S2CR: translation context, bank cb */
	wr32(GR0(0x800 + 4 * slot), want);
	dsb();
	wait_sync(GR0(0x70), GR0(0x74));		/* sTLBGSYNC / sTLBGSTATUS */
	m->smr = slot;
	m->smr_val = rd32(GR0(0x800 + 4 * slot));
	m->s2cr_val = rd32(GR0(0xc00 + 4 * slot));
	return 0;
}

int smmu_map_adsp(struct smmu_map *m)
{
	if (!g.ncb || !m->len || ((m->iova | m->pa | m->len | m->tables_pa) & 0xfff) ||
	    m->iova + m->len > (1ull << 32) || ((m->iova ^ (m->iova + m->len - 1)) >> 21) ||
	    (m->alias & ((1ull << 30) - 1)) || m->alias >= (1ull << 39))
		return -1;
	uint64_t t = m->tables_pa;
	volatile uint64_t *l1 = (volatile uint64_t *)t, *l2 = (volatile uint64_t *)(t + 0x1000),
		*l3 = (volatile uint64_t *)(t + 0x2000);
	for (unsigned i = 0; i < 3 * 512; i++)
		l1[i] = 0;
	const uint64_t leaf = 3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11;	/* 0xe43: page, AttrIndx 0 */
	l1[(m->iova >> 30) & 0x1ff] = (t + 0x1000) | 3;
	l1[((m->iova | m->alias) >> 30) & 0x1ff] = (t + 0x1000) | 3;
	l2[(m->iova >> 21) & 0x1ff] = (t + 0x2000) | 3;
	for (uint64_t o = 0; o < m->len; o += 0x1000)
		l3[((m->iova + o) >> 12) & 0x1ff] = (m->pa + o) | leaf;
	dsb();
	int cb = free_cb();
	if (cb < 0)
		return -2;
	uintptr_t c = cbase((unsigned)cb);
	const uint64_t ttbr = t | ((uint64_t)cb << 48);	/* ASID = bank */
	const uint32_t tcr = 25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23, tcr2 = 1u | 1u << 4 | 7u << 15;
	const uint32_t cbar = 1u << 16 | 3u << 8 | 0xfu << 12, sctlr = 0x1127;
	wr32(c + 0x00, 0);			/* SCTLR off while programming */
	wr32(c + 0x58, 0xffffffffu);		/* FSR: clear */
	wr32(c + 0x20, (uint32_t)ttbr);
	wr32(c + 0x24, (uint32_t)(ttbr >> 32));
	wr32(c + 0x28, 0);
	wr32(c + 0x2c, 0);
	wr32(c + 0x30, tcr);
	wr32(c + 0x10, tcr2);
	wr32(c + 0x38, 0xf404ff44u);		/* MAIR0 */
	wr32(c + 0x3c, 0);
	wr32(GR1(0x800 + 4 * cb), 1);		/* CBA2R: AArch64 */
	wr32(GR1(4 * cb), cbar);		/* CBAR: stage 1, stage 2 bypass */
	wr32(c + 0x610, (uint32_t)cb);		/* TLBIASID */
	wr32(c + 0x618, 0);			/* TLBIALL */
	wait_sync(c + 0x7f0, c + 0x7f4);	/* TLBSYNC / TLBSTATUS */
	wr32(c + 0x00, sctlr);			/* SCTLR last: M, TRE, AFE, CFRE, CFIE */
	dsb();
	uint64_t rb = (uint64_t)rd32(c + 0x24) << 32 | rd32(c + 0x20);
	if (rb != ttbr || rd32(c + 0x30) != tcr || (rd32(c + 0x10) & 7) != (tcr2 & 7) ||
	    (rd32(c) & ~0x1000u) != (sctlr & ~0x1000u) || rd32(GR1(4 * cb)) != cbar)
		return -3;
	m->cb = cb;
	return route(m) ? -4 : 0;
}

int smmu_fault(int cb, uint32_t *fsr, uint64_t *far, uint32_t *fsynr0)
{
	if (cb < 0 || (unsigned)cb >= g.ncb)
		return -1;
	uintptr_t c = cbase((unsigned)cb);
	*fsr = rd32(c + 0x58);
	*far = (uint64_t)rd32(c + 0x64) << 32 | rd32(c + 0x60);
	*fsynr0 = rd32(c + 0x68);
	return 0;
}
