/*
 * Minimal polled xHCI host on the DWC3 (see xhci.h). Sequence after the xHCI 1.1 spec (4.2 initialization,
 * 4.3 device slot setup, 4.11 TRBs) and Linux drivers/usb/host/xhci*.c + drivers/usb/dwc3/core.c as documentation.
 * One root port, one device, rings of 16 TRBs, interrupter 0 masked and polled.
 */
#include "xhci.h"
#include "sys.h"
#include "fb.h"
#include <string.h>

#define DWC		0x0a600000UL
#define QSCRATCH	0x0a6f8800UL
#define GCC_USB30_PRIM_GDSCR	0x0010f004UL
#define GCTL		0xc110
#define GSNPSID		0xc120
#define GUSB2PHYCFG	0xc200
#define DCTL		0xc704
#define DCTL_CSFTRST	(1u << 30)

enum { XS_START, XS_ROLE, XS_RESET, XS_RUN, XS_CONNECT, XS_PORTRESET, XS_SLOT, XS_ADDRESS, XS_DEV8, XS_DEV18,
       XS_CFG, XS_DONE };

#define NTRB		16
#define NEVT		64
#define MAX_SCRATCH	16

#define GUCTL		0xc12c
#define GFLADJ		0xc630
#define UTMI_CMD	0x0010f034UL		/* GCC_USB30_PRIM_MOCK_UTMI_CLK_SRC (the dwc3 "utmi_clk") */
#define UTMI_CFG	0x0010f038UL
#define UTMI_CBCR	0x0010f018UL
static int rcg_update(uint32_t cfg);
static uint32_t utmi_saved;		/* mock-UTMI RCG config to restore in xhci_stop, 0 = untouched */

static uint8_t xmem[0x5000] __attribute__((aligned(4096)));
#define ISO_N		64		/* isoch ring: 63 TRBs + link; buffer k belongs to ring slot k */
#define ISO_BUF		256
static uint8_t isomem[ISO_N * 16] __attribute__((aligned(4096)));
static uint8_t isobuf[ISO_N][ISO_BUF] __attribute__((aligned(4096)));
static uint8_t scratch[MAX_SCRATCH][4096] __attribute__((aligned(4096)));
#define M_DCBAA		0x0000
#define M_SPARRAY	0x0800
#define M_ERST		0x0a00
#define M_CMD		0x1000
#define M_EVT		0x1100
#define M_EP0		0x1600
#define M_OUTCTX	0x2000
#define M_INCTX		0x3000
#define M_DATA		0x4000

static uintptr_t op, rt, db;
static unsigned csz;
static struct ring { uint32_t off; unsigned idx; uint32_t cycle; } cmdr, ep0r;
static unsigned evt_idx;
static uint32_t evt_ccs;
static int (*ok_fn)(void);
static int g_slot, g_speed;
static unsigned g_port;

static inline uint64_t pa(uint32_t off) { return (uint64_t)(uintptr_t)(xmem + off); }
static inline volatile uint32_t *m32(uint32_t off) { return (volatile uint32_t *)(xmem + off); }
static void wr64(uintptr_t a, uint64_t v) { wr32(a, (uint32_t)v); wr32(a + 4, (uint32_t)(v >> 32)); dsb(); }

static void ring_init(struct ring *r, uint32_t off)
{
	r->off = off, r->idx = 0, r->cycle = 1;
	volatile uint32_t *l = m32(off + (NTRB - 1) * 16);
	l[0] = (uint32_t)pa(off), l[1] = (uint32_t)(pa(off) >> 32), l[2] = 0;
	l[3] = (6u << 10) | (1u << 1);		/* link, toggle cycle; cycle bit set when reached */
}

static uint64_t enqueue(struct ring *r, uint32_t p0, uint32_t p1, uint32_t status, uint32_t control)
{
	uint32_t o = r->off + r->idx * 16;
	volatile uint32_t *t = m32(o);
	t[0] = p0, t[1] = p1, t[2] = status;
	dsb();
	t[3] = (control & ~1u) | r->cycle;
	dsb();
	if (++r->idx == NTRB - 1) {
		volatile uint32_t *l = m32(r->off + (NTRB - 1) * 16);
		l[3] = (6u << 10) | (1u << 1) | r->cycle;
		dsb();
		r->idx = 0;
		r->cycle ^= 1;
	}
	return pa(o);
}

static int alive(uint64_t *tcheck)
{
	if (ok_fn && ms_since(*tcheck) >= 5) {
		*tcheck = ticks();
		return ok_fn();
	}
	return 1;
}

/* Waits for an event of the given type; others (port status change) are skipped. 0 = got it. */
static int wait_event(unsigned type, uint32_t ev[4], unsigned timeout_ms)
{
	uint64_t t0 = ticks(), tc = ticks();
	while (ms_since(t0) < timeout_ms) {
		if (!alive(&tc))
			return -20;
		volatile uint32_t *e = m32(M_EVT + evt_idx * 16);
		if ((e[3] & 1) != evt_ccs)
			continue;
		for (int i = 0; i < 4; i++)
			ev[i] = e[i];
		if (++evt_idx == NEVT) {
			evt_idx = 0;
			evt_ccs ^= 1;
		}
		wr64(rt + 0x20 + 0x18, pa(M_EVT + evt_idx * 16) | (1u << 3));	/* ERDP, clear EHB */
		if (((ev[3] >> 10) & 0x3f) == type)
			return 0;
	}
	return -21;
}

static int command(uint32_t p0, uint32_t p1, uint32_t control, uint32_t *cc, int *slot)
{
	enqueue(&cmdr, p0, p1, 0, control);
	wr32(db, 0);
	dsb();
	uint32_t ev[4];
	int r = wait_event(33, ev, 1000);
	if (r)
		return r;
	*cc = ev[2] >> 24;
	if (slot)
		*slot = (int)(ev[3] >> 24);
	return *cc == 1 ? 0 : -22;
}

/* GET_DESCRIPTOR-style control IN on EP0; returns the completion code (1 success, 13 short packet) or < 0. */
static int control_in_once(int slot, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint16_t len)
{
	memset(xmem + M_DATA, 0, 1024);
	enqueue(&ep0r, rtype | (uint32_t)req << 8 | (uint32_t)value << 16, index | (uint32_t)len << 16, 8,
		(2u << 10) | (1u << 6) | (3u << 16));			/* setup, IDT, TRT = IN data */
	enqueue(&ep0r, (uint32_t)pa(M_DATA), (uint32_t)(pa(M_DATA) >> 32), len, (3u << 10) | (1u << 16));	/* data IN */
	enqueue(&ep0r, 0, 0, 0, (4u << 10) | (1u << 5));		/* status OUT, IOC */
	wr32(db + 4u * (unsigned)slot, 1);
	dsb();
	uint32_t ev[4];
	int r = wait_event(32, ev, 1000);
	return r ? r : (int)(ev[2] >> 24);
}

/* A babble / transaction error / stall halts EP0 (xHCI 4.8.3). Reset Endpoint, then move its dequeue pointer past
 * the abandoned TDs to the current enqueue position, so the next control transfer starts clean. */
static struct xhci_result *g_res;
static int ep0_recover(int slot)
{
	uint32_t cc = 0;
	int e = command(0, 0, (14u << 10) | (1u << 16) | ((uint32_t)slot << 24), &cc, 0);	/* Reset Endpoint, DCI 1 */
	if (g_res)
		g_res->cc_reset_ep = cc;
	if (e && cc != 19)		/* 19: context state error (EP0 was not halted) is fine */
		return e;
	uint64_t deq = pa(ep0r.off + ep0r.idx * 16) | ep0r.cycle;
	e = command((uint32_t)deq, (uint32_t)(deq >> 32), (16u << 10) | (1u << 16) | ((uint32_t)slot << 24), &cc, 0);
	if (g_res)
		g_res->cc_set_deq = cc;
	return e;
}

/* Up to three attempts while the bus reports babble (3) or a transaction error (4) even after the controller's own
 * CErr retries; a stall (6) is the device's answer, so EP0 is recovered but the request is not repeated. */
static int ep0_retry(int c, int slot, int *attempt)
{
	if (c != 3 && c != 4 && c != 6)
		return 0;
	if (g_res)
		g_res->ep0_errors++, g_res->ep0_last_cc = (uint32_t)c;
	if (ep0_recover(slot))
		return 0;
	if (c == 6 || ++*attempt >= 3)
		return 0;
	delay_ms(20);
	return 1;
}

static int control_in(int slot, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint16_t len)
{
	int c, attempt = 0;
	do
		c = control_in_once(slot, rtype, req, value, index, len);
	while (ep0_retry(c, slot, &attempt));
	return c;
}

static uint32_t portsc_neutral(uint32_t v)
{
	const uint32_t ro = (1u << 0) | (1u << 3) | (0xfu << 10) | (1u << 30);
	const uint32_t rws = (0xfu << 5) | (1u << 9) | (0x3u << 14) | (0x7u << 25);
	return v & (ro | rws);
}

static int wait_bits(uintptr_t a, uint32_t mask, uint32_t want, unsigned timeout_ms)
{
	uint64_t t0 = ticks(), tc = ticks();
	while ((rd32(a) & mask) != want) {
		if (ms_since(t0) >= timeout_ms)
			return -1;
		if (!alive(&tc))
			return -20;
	}
	return 0;
}

int xhci_probe(struct xhci_result *r, int (*still_ok)(void))
{
	memset(r, 0, sizeof(*r));
	g_res = r;
	ok_fn = still_ok;
	r->stage = XS_START;
	if (!(rd32(GCC_USB30_PRIM_GDSCR) & (1u << 31)))
		return r->err = -1;
	r->gsnpsid = rd32(DWC + GSNPSID);
	r->gctl_before = rd32(DWC + GCTL);
	if ((r->gsnpsid & 0xffff0000u) != 0x55330000u)
		return r->err = -2;
	memset(xmem, 0, sizeof(xmem));

	/* DWC3 to host: core soft reset (device-side register, resets the whole core), then PRTCAPDIR = host.
	 * dwc3-msm drops the VBUS override in QSCRATCH for host mode. Quirks from the stock DT:
	 * snps,disable-clk-gating (GCTL.DSBLCLKGTNG), dis_u2_susphy, dis_enblslpm (GUSB2PHYCFG bits 6 and 8). */
	r->stage = XS_ROLE;
	/* Frame timing: GUCTL.REFCLKPER (52 ns) and GFLADJ (240 MHz decrement 25, REFCLK_LPM_SEL) say the reference
	 * clock is 19.2 MHz, but ABL leaves the mock-UTMI clock at 60 MHz (GPLL0 / 10), which made (micro)frames 3.125x
	 * too short (usbhost runs 2 and 4, usbclk run 1). Run it from XO like dwc3-msm (utmi_clk 19.2 MHz) while we are
	 * the host; xhci_stop puts ABL's setting back for the device-mode USB log. */
	r->utmi_cfg_found = rd32(UTMI_CFG);
	if ((r->utmi_cfg_found & 0x71fu) != 1u) {
		r->utmi_rc = rcg_update((r->utmi_cfg_found & ~0x71fu) | 1u);
		utmi_saved = r->utmi_cfg_found;
	}
	r->utmi_cfg_set = rd32(UTMI_CFG);
	r->guctl = rd32(DWC + GUCTL), r->gfladj = rd32(DWC + GFLADJ);
	wr32(QSCRATCH + 0x10, rd32(QSCRATCH + 0x10) & ~((1u << 20) | (1u << 28)));
	wr32(QSCRATCH + 0x30, rd32(QSCRATCH + 0x30) & ~(1u << 24));
	wr32(DWC + DCTL, DCTL_CSFTRST);
	dsb();
	uint64_t t0 = ticks();
	while ((rd32(DWC + DCTL) & DCTL_CSFTRST) && ms_since(t0) < 500)
		;
	if (rd32(DWC + DCTL) & DCTL_CSFTRST)
		return r->err = -3;
	wr32(DWC + GCTL, (rd32(DWC + GCTL) & ~(3u << 12)) | (1u << 12) | 1u);
	wr32(DWC + GUSB2PHYCFG, rd32(DWC + GUSB2PHYCFG) & ~((1u << 6) | (1u << 8)));
	dsb();
	delay_ms(10);

	uint32_t caplen = rd32(DWC) & 0xff;
	r->hciversion = (uint16_t)(rd32(DWC) >> 16);
	r->hcs1 = rd32(DWC + 4), r->hcs2 = rd32(DWC + 8), r->hcc1 = rd32(DWC + 0x10);
	op = DWC + caplen, rt = DWC + (rd32(DWC + 0x18) & ~0x1fu), db = DWC + (rd32(DWC + 0x14) & ~3u);
	csz = (r->hcc1 & 4) ? 64 : 32;
	r->pagesize = rd32(op + 0x08);
	r->nscratch = ((r->hcs2 >> 27) & 0x1f) | (((r->hcs2 >> 21) & 0x1f) << 5);

	r->stage = XS_RESET;
	if (wait_bits(op + 4, 1u << 11, 0, 1000))			/* CNR */
		return r->err = -4;
	wr32(op, rd32(op) & ~1u);
	if (wait_bits(op + 4, 1, 1, 100))				/* HCH */
		return r->err = -5;
	wr32(op, 1u << 1);						/* HCRST */
	dsb();
	delay_ms(1);
	if (wait_bits(op, 1u << 1, 0, 1000) || wait_bits(op + 4, 1u << 11, 0, 1000))
		return r->err = -6;

	/* extended capabilities: supported protocols (which root port is USB 2), legacy handoff */
	uint32_t x = (r->hcc1 >> 16) & 0xffff;
	for (unsigned guard = 0; x && guard < 32; guard++) {
		uintptr_t a = DWC + 4u * x;
		uint32_t c = rd32(a), id = c & 0xff, next = (c >> 8) & 0xff;
		if (id == 1) {
			wr32(a, c | (1u << 24));
			wait_bits(a, 1u << 16, 0, 100);
		} else if (id == 2) {
			uint32_t d2 = rd32(a + 8);
			if ((c >> 24) == 2)
				r->usb2_port = d2 & 0xff, r->usb2_count = (d2 >> 8) & 0xff;
			else if ((c >> 24) == 3)
				r->usb3_port = d2 & 0xff, r->usb3_count = (d2 >> 8) & 0xff;
		}
		x = next ? x + next : 0;
	}
	if (r->nscratch > MAX_SCRATCH)
		return r->err = -7;

	unsigned slots = r->hcs1 & 0xff;
	wr32(op + 0x38, slots < 8 ? slots : 8);			/* CONFIG.MaxSlotsEn */
	volatile uint64_t *dcbaa = (volatile uint64_t *)(xmem + M_DCBAA);
	volatile uint64_t *spa = (volatile uint64_t *)(xmem + M_SPARRAY);
	for (unsigned i = 0; i < r->nscratch; i++)
		spa[i] = (uint64_t)(uintptr_t)scratch[i];
	if (r->nscratch)
		dcbaa[0] = pa(M_SPARRAY);
	dsb();
	wr64(op + 0x30, pa(M_DCBAA));
	ring_init(&cmdr, M_CMD);
	wr64(op + 0x18, pa(M_CMD) | 1);					/* CRCR, RCS = 1 */
	volatile uint32_t *erst = m32(M_ERST);
	erst[0] = (uint32_t)pa(M_EVT), erst[1] = (uint32_t)(pa(M_EVT) >> 32), erst[2] = NEVT, erst[3] = 0;
	evt_idx = 0, evt_ccs = 1;
	dsb();
	uintptr_t ir = rt + 0x20;
	wr32(ir + 0x00, 1);						/* IMAN: IP cleared, IE off (polled) */
	wr32(ir + 0x08, 1);						/* ERSTSZ */
	wr64(ir + 0x18, pa(M_EVT));					/* ERDP */
	wr64(ir + 0x10, pa(M_ERST));					/* ERSTBA (last) */

	r->stage = XS_RUN;
	wr32(op, 1);							/* RUN, interrupts off */
	if (wait_bits(op + 4, 1, 0, 100))
		return r->err = -8;
	unsigned port = r->usb2_port ? r->usb2_port : 1;
	uintptr_t ps = op + 0x400 + 0x10 * (port - 1);
	if (!(rd32(ps) & (1u << 9))) {
		wr32(ps, portsc_neutral(rd32(ps)) | (1u << 9));		/* port power */
		delay_ms(20);
	}
	r->portsc_run = rd32(ps);

	r->stage = XS_CONNECT;
	t0 = ticks();
	if (wait_bits(ps, 1, 1, 3000))
		return r->err = -9;
	r->connect_ms = (uint32_t)ms_since(t0);
	delay_ms(100);							/* attach debounce (USB 2.0 7.1.7.3) */
	r->portsc_conn = rd32(ps);

	r->stage = XS_PORTRESET;
	t0 = ticks();
	wr32(ps, portsc_neutral(rd32(ps)) | (1u << 4));			/* PR */
	if (wait_bits(ps, 1u << 21, 1u << 21, 500))			/* PRC */
		return r->err = -10;
	r->reset_ms = (uint32_t)ms_since(t0);
	r->portsc_reset = rd32(ps);
	wr32(ps, portsc_neutral(r->portsc_reset) | (r->portsc_reset & (0x7fu << 17)));	/* clear change bits */
	if (!(r->portsc_reset & 2))
		return r->err = -11;					/* not enabled */
	r->speed = (int)((r->portsc_reset >> 10) & 0xf);
	delay_ms(10);							/* reset recovery */

	r->stage = XS_SLOT;
	int e = command(0, 0, 9u << 10, &r->cc_enable, &r->slot);
	if (e || r->slot <= 0 || r->slot > 8)
		return r->err = e ? e : -12;

	r->stage = XS_ADDRESS;
	unsigned mps = r->speed == 3 ? 64 : 8;
	ring_init(&ep0r, M_EP0);
	memset(xmem + M_INCTX, 0, 0x1000);
	memset(xmem + M_OUTCTX, 0, 0x1000);
	volatile uint32_t *icc = m32(M_INCTX), *sl = m32(M_INCTX + csz), *ep0 = m32(M_INCTX + 2 * csz);
	icc[1] = 3;							/* add slot + EP0 */
	sl[0] = (1u << 27) | ((uint32_t)r->speed << 20);
	sl[1] = port << 16;
	ep0[1] = (3u << 1) | (4u << 3) | (mps << 16);			/* CErr 3, control, MPS */
	ep0[2] = (uint32_t)pa(M_EP0) | 1, ep0[3] = (uint32_t)(pa(M_EP0) >> 32);
	ep0[4] = 8;
	dcbaa[r->slot] = pa(M_OUTCTX);
	dsb();
	e = command((uint32_t)pa(M_INCTX), (uint32_t)(pa(M_INCTX) >> 32), (11u << 10) | ((uint32_t)r->slot << 24),
		    &r->cc_address, 0);
	if (e)
		return r->err = e;
	delay_ms(5);

	r->stage = XS_DEV8;
	int c = control_in(r->slot, 0x80, 6, 0x0100, 0, 8);
	r->cc_dev8 = (uint32_t)c;
	if (c != 1 && c != 13)
		return r->err = c < 0 ? c : -13;
	unsigned mps0 = xmem[M_DATA + 7];
	if (mps0 && mps0 != mps && (mps0 == 8 || mps0 == 16 || mps0 == 32 || mps0 == 64)) {
		icc[0] = 0, icc[1] = 2;					/* evaluate EP0 */
		ep0[1] = (ep0[1] & 0xffffu) | (mps0 << 16);
		dsb();
		e = command((uint32_t)pa(M_INCTX), (uint32_t)(pa(M_INCTX) >> 32),
			    (13u << 10) | ((uint32_t)r->slot << 24), &r->cc_eval, 0);
		if (e)
			return r->err = e;
	}

	r->stage = XS_DEV18;
	c = control_in(r->slot, 0x80, 6, 0x0100, 0, 18);
	r->cc_dev18 = (uint32_t)c;
	if (c != 1 && c != 13)
		return r->err = c < 0 ? c : -14;
	memcpy(r->dev, xmem + M_DATA, 18);

	r->stage = XS_CFG;
	c = control_in(r->slot, 0x80, 6, 0x0200, 0, 9);
	r->cc_cfg9 = (uint32_t)c;
	if (c != 1 && c != 13)
		return r->err = c < 0 ? c : -15;
	unsigned total = xmem[M_DATA + 2] | (unsigned)xmem[M_DATA + 3] << 8;
	if (total > sizeof(r->cfg))
		total = sizeof(r->cfg);
	c = control_in(r->slot, 0x80, 6, 0x0200, 0, (uint16_t)total);
	r->cc_cfg = (uint32_t)c;
	if (c != 1 && c != 13)
		return r->err = c < 0 ? c : -16;
	memcpy(r->cfg, xmem + M_DATA, total);
	r->cfg_len = (uint16_t)total;
	r->stage = XS_DONE;
	g_slot = r->slot, g_speed = r->speed, g_port = port;
	return 0;
}

/* Control OUT (or no data stage when len = 0); returns the completion code or < 0. */
static int control_out_once(uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, const uint8_t *data, uint16_t len)
{
	if (len)
		memcpy(xmem + M_DATA, data, len);
	enqueue(&ep0r, rtype | (uint32_t)req << 8 | (uint32_t)value << 16, index | (uint32_t)len << 16, 8,
		(2u << 10) | (1u << 6) | (len ? 2u << 16 : 0));		/* setup, IDT, TRT = OUT data / none */
	if (len)
		enqueue(&ep0r, (uint32_t)pa(M_DATA), (uint32_t)(pa(M_DATA) >> 32), len, 3u << 10);	/* data OUT */
	enqueue(&ep0r, 0, 0, 0, (4u << 10) | (1u << 5) | (1u << 16));	/* status IN, IOC */
	wr32(db + 4u * (unsigned)g_slot, 1);
	dsb();
	uint32_t ev[4];
	int r = wait_event(32, ev, 1000);
	return r ? r : (int)(ev[2] >> 24);
}

static int control_out(uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, const uint8_t *data, uint16_t len)
{
	int c, attempt = 0;
	do
		c = control_out_once(rtype, req, value, index, data, len);
	while (ep0_retry(c, g_slot, &attempt));
	return c;
}

int xhci_control_in(uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint8_t *out, uint16_t len)
{
	int c = control_in(g_slot, rtype, req, value, index, len);
	if (out && len)
		memcpy(out, xmem + M_DATA, len);
	return c;
}

static struct { uint32_t dci, mps, idx, cycle, queued, next, resyncs, missed; } iso;
#define ISO_LEAD	4		/* first frame scheduled this many 1 ms frames after MFINDEX (IST is 1 microframe) */

/* current (micro)frame counter: MFINDEX bits 13:0 count 125 us microframes; frame = MFINDEX >> 3 (11 bits) */
static uint32_t frame_now(void) { return (rd32(rt) >> 3) & 0x7ff; }
static uint32_t iso_pa(unsigned k) { return (uint32_t)(uintptr_t)isobuf[k]; }

static void iso_queue_one(void)
{
	unsigned k = iso.idx;
	volatile uint32_t *t = (volatile uint32_t *)(isomem + 16 * k);
	/* Explicit Frame ID, one TD per 1 ms frame (as Linux does when HCC1.CFC is set). SIA ("as soon as possible")
	 * made this DWC3 run the TDs back to back: 3125 packets/s from a FS endpoint with a 1 ms interval. If the next
	 * frame is already (nearly) past or implausibly far ahead, restart the schedule a few frames ahead. */
	uint32_t d = (iso.next - frame_now()) & 0x7ff;
	if (d < 2 || d > 512) {
		iso.next = frame_now() + ISO_LEAD;
		iso.resyncs++;
	}
	uint32_t fid = iso.next++ & 0x7ff;
	t[0] = iso_pa(k), t[1] = 0, t[2] = iso.mps;
	dsb();
	t[3] = (5u << 10) | (fid << 20) | (1u << 5) | (1u << 2) | iso.cycle;	/* isoch, Frame ID, IOC, ISP */
	dsb();
	if (++iso.idx == ISO_N - 1) {
		volatile uint32_t *l = (volatile uint32_t *)(isomem + 16 * (ISO_N - 1));
		l[3] = (6u << 10) | (1u << 1) | iso.cycle;
		dsb();
		iso.idx = 0;
		iso.cycle ^= 1;
	}
	iso.queued++;
}

int xhci_audio_start(struct xhci_audio *a)
{
	uint32_t cc = 0;
	a->cc_setcfg = (uint32_t)control_out(0x00, 9, 1, 0, 0, 0);	/* SET_CONFIGURATION 1 */
	if (a->cc_setcfg != 1)
		return -30;
	/* Configure Endpoint: add the isoch IN endpoint (DCI = 2 * number + 1) */
	iso.dci = 2u * (a->ep & 0xf) + 1, iso.mps = a->mps, iso.idx = 0, iso.cycle = 1, iso.queued = 0;
	iso.resyncs = 0, iso.missed = 0;
	memset(isomem, 0, sizeof(isomem));
	volatile uint32_t *l = (volatile uint32_t *)(isomem + 16 * (ISO_N - 1));
	l[0] = (uint32_t)(uintptr_t)isomem, l[1] = 0, l[2] = 0, l[3] = (6u << 10) | (1u << 1);
	memset(xmem + M_INCTX, 0, 0x1000);
	volatile uint32_t *icc = m32(M_INCTX), *sl = m32(M_INCTX + csz), *ep = m32(M_INCTX + (iso.dci + 1) * csz);
	icc[1] = 1u | (1u << iso.dci);
	sl[0] = (iso.dci << 27) | ((uint32_t)g_speed << 20);
	sl[1] = g_port << 16;
	unsigned interval = g_speed == 3 ? a->interval - 1 : a->interval - 1 + 3;	/* 2^n x 125 us; FS: frames */
	ep[0] = interval << 16;
	ep[1] = (5u << 3) | (a->mps << 16);				/* isoch IN, CErr 0, burst 0 */
	ep[2] = (uint32_t)(uintptr_t)isomem | 1, ep[3] = 0;
	ep[4] = (a->mps << 16) | (a->avg_len & 0xffff);		/* max ESIT payload, average TRB length */
	dsb();
	int e = command((uint32_t)pa(M_INCTX), (uint32_t)(pa(M_INCTX) >> 32), (12u << 10) | ((uint32_t)g_slot << 24),
			&cc, 0);
	a->cc_cfgep = cc;
	if (e)
		return -31;
	a->cc_setif = (uint32_t)control_out(0x01, 11, a->alt, a->iface, 0, 0);	/* SET_INTERFACE */
	if (a->cc_setif != 1)
		return -32;
	if (a->rate) {
		uint8_t f[3] = { (uint8_t)a->rate, (uint8_t)(a->rate >> 8), (uint8_t)(a->rate >> 16) };
		a->cc_setcur = (uint32_t)control_out(0x22, 0x01, 0x0100, a->ep, f, 3);	/* SET_CUR sampling freq */
		uint8_t g[3] = { 0 };
		a->cc_getcur = (uint32_t)xhci_control_in(0xa2, 0x81, 0x0100, a->ep, g, 3);
		a->rate_read = g[0] | g[1] << 8 | (uint32_t)g[2] << 16;
	}
	if (a->fu_id) {			/* GET_CUR mute / volume, master channel, on interface 0 */
		uint8_t m[2] = { 0 };
		a->cc_mute = (uint32_t)xhci_control_in(0xa1, 0x81, 0x0100, (uint16_t)(a->fu_id << 8), m, 1);
		a->mute = m[0];
		a->cc_vol = (uint32_t)xhci_control_in(0xa1, 0x81, 0x0200, (uint16_t)(a->fu_id << 8), m, 2);
		a->vol = (int16_t)(m[0] | m[1] << 8);
	}
	iso.next = frame_now() + ISO_LEAD;
	for (unsigned i = 0; i < 32; i++)
		iso_queue_one();
	iso.resyncs = 0;
	wr32(db + 4u * (unsigned)g_slot, iso.dci);
	dsb();
	return 0;
}

/* Drains the event ring: every isoch completion goes to on_packet, and its slot is queued again. */
unsigned xhci_audio_poll(void (*on_packet)(const uint8_t *p, unsigned len, unsigned cc))
{
	unsigned n = 0;
	for (;;) {
		volatile uint32_t *e = m32(M_EVT + evt_idx * 16);
		if ((e[3] & 1) != evt_ccs)
			break;
		uint32_t ev[4] = { e[0], e[1], e[2], e[3] };
		if (++evt_idx == NEVT) {
			evt_idx = 0;
			evt_ccs ^= 1;
		}
		wr64(rt + 0x20 + 0x18, pa(M_EVT + evt_idx * 16) | (1u << 3));
		if (((ev[3] >> 10) & 0x3f) != 32 || ((ev[3] >> 16) & 0x1f) != iso.dci)
			continue;
		uint32_t ptr = ev[0], cc = ev[2] >> 24, resid = ev[2] & 0xffffff;
		unsigned k = (ptr - (uint32_t)(uintptr_t)isomem) / 16;
		unsigned len = resid <= iso.mps ? iso.mps - resid : 0;
		if (cc == 14 || cc == 15 || k >= ISO_N - 1) {	/* ring underrun/overrun: no TD consumed */
			on_packet(0, 0, cc);
			continue;
		}
		if (cc == 23)
			iso.missed++;
		on_packet(isobuf[k], (cc == 1 || cc == 13) ? len : 0, cc);
		iso_queue_one();
		n++;
	}
	if (n)
		wr32(db + 4u * (unsigned)g_slot, iso.dci);
	return n;
}

uint32_t xhci_mfindex(void)
{
	return op ? rd32(rt) & 0x3fff : 0;
}

void xhci_audio_stats(unsigned *resyncs, unsigned *missed)
{
	*resyncs = iso.resyncs, *missed = iso.missed;
}

static void utmi_restore(void)
{
	if (utmi_saved) {
		rcg_update(utmi_saved);
		utmi_saved = 0;
	}
}

void xhci_stop(void)
{
	if (!op) {
		utmi_restore();
		return;
	}
	wr32(op, rd32(op) & ~1u);
	uint64_t t0 = ticks();
	while (!(rd32(op + 4) & 1) && ms_since(t0) < 100)
		;
	ok_fn = 0;
	utmi_restore();
}

/* ---- frame-clock test (no device needed) ----
 * Brings the DWC3 up as an xHCI host without port power, sets RUN and measures how fast MFINDEX (125 us
 * microframes) advances against CNTVCT: 8000/s is right. Variants: 0 = clocks as found; 1 = mock-UTMI clock
 * (GCC_USB30_PRIM_MOCK_UTMI_CLK_SRC, the dwc3 "utmi_clk") switched to XO 19.2 MHz; 2 = clock as found, GUCTL
 * REFCLKPER / GFLADJ programmed for a 60 MHz reference as Linux dwc3_ref_clk_period does. Everything is put back. */
static int rcg_update(uint32_t cfg)
{
	wr32(UTMI_CFG, cfg);
	dsb();
	wr32(UTMI_CMD, rd32(UTMI_CMD) | 1u);
	dsb();
	uint64_t t0 = ticks();
	while ((rd32(UTMI_CMD) & 1u) && ms_since(t0) < 20)
		;
	return (rd32(UTMI_CMD) & 1u) ? -1 : 0;
}

static int host_up_measure(int variant, struct xhci_clk *c)
{
	wr32(DWC + DCTL, DCTL_CSFTRST);
	dsb();
	uint64_t t0 = ticks();
	while ((rd32(DWC + DCTL) & DCTL_CSFTRST) && ms_since(t0) < 500)
		;
	if (rd32(DWC + DCTL) & DCTL_CSFTRST)
		return -3;
	wr32(DWC + GCTL, (rd32(DWC + GCTL) & ~(3u << 12)) | (1u << 12) | 1u);
	wr32(DWC + GUSB2PHYCFG, rd32(DWC + GUSB2PHYCFG) & ~((1u << 6) | (1u << 8)));
	if (variant == 2) {
		/* 60 MHz: period 16 ns (truncated); fladj = 125000 * 1e9 / (60e6 * 16) - 125000 = 5208; decr = 480/60 = 8 */
		wr32(DWC + GUCTL, (rd32(DWC + GUCTL) & 0x003fffffu) | (16u << 22));
		uint32_t g = rd32(DWC + GFLADJ) & ~((0x3fffu << 8) | (0x7fu << 24) | (1u << 31));
		wr32(DWC + GFLADJ, g | (5208u << 8) | (4u << 24));
	}
	dsb();
	delay_ms(10);
	c->guctl[variant] = rd32(DWC + GUCTL), c->gfladj[variant] = rd32(DWC + GFLADJ);
	c->utmi_cfg[variant] = rd32(UTMI_CFG);
	uint32_t caplen = rd32(DWC) & 0xff;
	op = DWC + caplen, rt = DWC + (rd32(DWC + 0x18) & ~0x1fu), db = DWC + (rd32(DWC + 0x14) & ~3u);
	if (wait_bits(op + 4, 1u << 11, 0, 1000))
		return -4;
	wr32(op, rd32(op) & ~1u);
	if (wait_bits(op + 4, 1, 1, 100))
		return -5;
	wr32(op, 1u << 1);						/* HCRST */
	dsb();
	delay_ms(1);
	if (wait_bits(op, 1u << 1, 0, 1000) || wait_bits(op + 4, 1u << 11, 0, 1000))
		return -6;
	memset(xmem, 0, sizeof(xmem));
	dsb();
	wr32(op + 0x38, 1);
	wr64(op + 0x30, pa(M_DCBAA));
	ring_init(&cmdr, M_CMD);
	wr64(op + 0x18, pa(M_CMD) | 1);
	wr32(op, 1u);							/* RUN, no interrupts */
	if (wait_bits(op + 4, 1, 0, 100))
		return -7;
	delay_ms(5);
	/* count microframes for 200 ms, sampling every ~0.5 ms so the 14-bit MFINDEX cannot wrap unseen */
	uint32_t last = rd32(rt) & 0x3fff, total = 0;
	uint64_t ts = ticks(), tl = ts;
	while (ms_since(ts) < 200) {
		uint64_t tn = ticks();
		if ((tn - tl) * 2000 < tick_hz())
			continue;
		tl = tn;
		uint32_t m = rd32(rt) & 0x3fff;
		total += (m - last) & 0x3fff;
		last = m;
	}
	uint32_t m = rd32(rt) & 0x3fff;
	uint64_t te = ticks();
	total += (m - last) & 0x3fff;
	c->uframes_per_s[variant] = (uint32_t)((uint64_t)total * tick_hz() / (te - ts));
	wr32(op, rd32(op) & ~1u);
	wait_bits(op + 4, 1, 1, 100);
	return 0;
}

int xhci_clock_test(struct xhci_clk *c)
{
	memset(c, 0, sizeof(*c));
	ok_fn = 0;
	if (!(rd32(GCC_USB30_PRIM_GDSCR) & (1u << 31)))
		return -1;
	if ((rd32(DWC + GSNPSID) & 0xffff0000u) != 0x55330000u)
		return -2;
	c->guctl0 = rd32(DWC + GUCTL), c->gfladj0 = rd32(DWC + GFLADJ), c->gctl0 = rd32(DWC + GCTL);
	c->utmi_cmd0 = rd32(UTMI_CMD), c->utmi_cfg0 = rd32(UTMI_CFG), c->utmi_cbcr0 = rd32(UTMI_CBCR);
	wr32(QSCRATCH + 0x10, rd32(QSCRATCH + 0x10) & ~((1u << 20) | (1u << 28)));
	wr32(QSCRATCH + 0x30, rd32(QSCRATCH + 0x30) & ~(1u << 24));

	c->rc[0] = host_up_measure(0, c);

	c->rcg_rc = rcg_update((c->utmi_cfg0 & ~0x71fu) | 1u);		/* XO (source 0), divide by 1 */
	c->rc[1] = c->rcg_rc ? -10 : host_up_measure(1, c);
	c->rcg_back_rc = rcg_update(c->utmi_cfg0);

	c->rc[2] = host_up_measure(2, c);
	wr32(DWC + GUCTL, c->guctl0);
	wr32(DWC + GFLADJ, c->gfladj0);
	dsb();
	c->guctl_end = rd32(DWC + GUCTL), c->gfladj_end = rd32(DWC + GFLADJ), c->utmi_cfg_end = rd32(UTMI_CFG);
	op = 0;
	return 0;
}
