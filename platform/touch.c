/* GT9896 touchscreen over GENI I2C (see touch.h). Port of ios-sweet's sweet_touch.c (sweet path only). */
#include <string.h>
#include "touch.h"
#include "sys.h"

#define GCC		0x00100000UL
#define GCC_VOTE	0x5200cu			/* APCS clock branch enable vote */
#define VOTE_MASK	((0x0fu << 18) | (1u << 23))	/* QUP wrapper 1 (core, core 2x, m/s AHB) + its SE1 */
#define SE_RCG		0x18148u			/* QUPV3_WRAP1_S1 clock source (CMD; CFG +4, DFS +0x14) */
#define SE_BRANCH	0x18144u
#define TLMM		0x03900000UL			/* TLMM north tile: every pin used here */
#define GPIO_CFG(n)	((uintptr_t)(n) * 0x1000u)
#define GPIO_IO(n)	(GPIO_CFG(n) + 4u)
#define SE		0x00a84000UL

#define PIN_SDA		6
#define PIN_SCL		7
#define PIN_RST		8
#define PIN_IRQ		9
#define PIN_VDD		90

#define ADDR		0x5d
#define PID_REG		0x4022u
#define EVENT_REG	0x4180u
#define HEAD_LEN	8u
#define POINT_LEN	8u

#define SE_STATUS	0x040u
#define SE_MCLK		0x048u
#define SE_FW		0x068u
#define SE_CLK_SEL	0x07cu
#define SE_DMA		0x258u
#define SE_TX_LEN	0x26cu
#define SE_RX_LEN	0x270u
#define SE_SCL		0x278u
#define SE_CMD		0x600u
#define SE_CTRL		0x604u
#define SE_IRQ		0x610u
#define SE_IRQ_EN	0x614u
#define SE_IRQ_CLR	0x618u
#define SE_TX		0x700u
#define SE_RX		0x780u
#define SE_TX_COUNT	0x800u
#define SE_RX_COUNT	0x804u
#define SE_HW_TX	0xe24u
#define SE_HW_RX	0xe28u
#define SE_TX_WM	0x80cu
#define SE_RX_WM_IRQ	(1u << 26)
#define SE_RX_LAST	(1u << 27)
#define SE_TX_WM_IRQ	(1u << 30)
#define SE_DONE		(1u << 0)
#define SE_NACK		(1u << 10)
#define SE_ERRORS	(0x3eu | (1u << 9) | (1u << 10) | (1u << 12) | (1u << 13))
#define SE_EVENTS	(SE_DONE | SE_ERRORS | SE_RX_WM_IRQ | SE_RX_LAST | SE_TX_WM_IRQ)
#define SE_PACK0	0x0007f8feu			/* Linux 8-bit packing: MSB first on the wire */
#define SE_PACK1	0x000ffefeu

#define E_IO		-5
#define E_NXIO		-6
#define E_BUSY		-16
#define E_TIMEDOUT	-110

static struct {
	int dead;
	uint32_t sent, got, irq_last, irq_seen;
	uint32_t active;
	struct touch_point cur[TOUCH_MAXP];
	int ncur;
	unsigned polls;
} st;
static struct touch_stats ts;

const struct touch_stats *touch_stats(void) { return &ts; }

static void udelay(unsigned us)
{
	uint64_t t0 = ticks(), n = (uint64_t)us * tick_hz() / 1000000u;
	while (ticks() - t0 < n)
		;
}

static uint32_t se_rd(uint32_t off) { return rd32(SE + off); }
static void se_wr(uint32_t off, uint32_t v) { dsb(); wr32(SE + off, v); dsb(); }

static int wait_clear(uintptr_t a, uint32_t mask)
{
	for (unsigned i = 0; i < 5000; i++) {
		if (!(rd32(a) & mask))
			return 1;
		udelay(1);
	}
	return 0;
}

static void gpio(unsigned pin, unsigned mux, unsigned pull, unsigned drive, int out, int high)
{
	uintptr_t cfg_a = TLMM + GPIO_CFG(pin), io_a = TLMM + GPIO_IO(pin);
	if (out)	/* the latch first, then the output enable (reset is active low) */
		wr32(io_a, (rd32(io_a) & ~2u) | (high ? 2u : 0u));
	uint32_t cfg = rd32(cfg_a) & ~0x3ffu;
	cfg |= (mux << 2) | pull | (drive << 6) | (out ? 0x200u : 0u);
	wr32(cfg_a, cfg);
	dsb();
}

static int clocks(struct touch_info *ti)
{
	wr32(GCC + GCC_VOTE, rd32(GCC + GCC_VOTE) | VOTE_MASK);
	dsb();
	ti->gcc_vote = rd32(GCC + GCC_VOTE);
	ti->rcg = rd32(GCC + SE_RCG);
	uint32_t cfg = rd32(GCC + SE_RCG + 4u), dfs = rd32(GCC + SE_RCG + 0x14u);
	ti->rcg_cfg = cfg;
	if (dfs & 1u) {		/* DFS mode: SE CLK_SEL 0 = level 0, which must be XO / 1 */
		if ((rd32(GCC + SE_RCG + 0x1cu) & 0x371fu) != 1u)
			return -1;
	} else {		/* XO, divider 1: 19.2 MHz */
		cfg = (cfg & ~(0x371fu | (1u << 20))) | 1u;
		wr32(GCC + SE_RCG + 4u, cfg);
		wr32(GCC + SE_RCG, rd32(GCC + SE_RCG) | 1u);
		if (!wait_clear(GCC + SE_RCG, 1u))
			return -2;
	}
	static const uint32_t br[] = { 0x18004, 0x18008, 0x1800c, 0x18010, SE_BRANCH };
	for (unsigned i = 0; i < sizeof(br) / sizeof(br[0]); i++)
		if (!wait_clear(GCC + br[i], 1u << 31))
			return -3 - (int)i;
	return 0;
}

static int se_init(struct touch_info *ti)
{
	uint32_t fw = se_rd(SE_FW), tx = se_rd(SE_HW_TX), rx = se_rd(SE_HW_RX);
	ti->se_fw = fw, ti->se_hw_tx = tx, ti->se_hw_rx = rx;
	if (((fw >> 8) & 0xffu) != 3u || (se_rd(0x64) & 1u) || ((tx >> 24) & 0x3fu) != 32u ||
	    ((rx >> 24) & 0x3fu) != 32u || ((tx >> 16) & 0x3fu) < 2u || ((rx >> 16) & 0x3fu) < 2u)
		return -1;		/* not FIFO-mode I2C firmware with 32-bit FIFOs */
	if (se_rd(SE_STATUS) & 0x1001u)
		return -2;		/* busy */
	se_wr(0xe18, 0);		/* no GSI events */
	se_wr(0xe1c, 0);		/* no external IRQ routing: polled */
	se_wr(0x644, 0);
	se_wr(SE_IRQ_CLR, 0xffffffffu);
	se_wr(0x648, 0xffffffffu);
	se_wr(SE_DMA, 0);
	se_wr(0x28, se_rd(0x28) | 0x7fu);
	se_wr(0xe30, se_rd(0xe30) | 0x0fu);
	se_wr(0x24, 0x7f);
	se_wr(0x20, 1);
	se_wr(SE_CLK_SEL, 0);
	se_wr(SE_MCLK, (7u << 4) | 1u);
	se_wr(SE_SCL, (10u << 20) | (11u << 10) | 26u);	/* 100 kHz from 19.2 MHz */
	se_wr(0x254, 0);
	se_wr(0x260, SE_PACK0);
	se_wr(0x264, SE_PACK1);
	se_wr(0x284, SE_PACK0);
	se_wr(0x288, SE_PACK1);
	se_wr(SE_TX_WM, 0);
	se_wr(0x810, 0);
	se_wr(0x814, ((rx >> 16) & 0x3fu) - 1u);
	se_wr(SE_IRQ_EN, SE_EVENTS);
	if (se_rd(0x260) != SE_PACK0 || se_rd(0x264) != SE_PACK1 || se_rd(0x284) != SE_PACK0 ||
	    se_rd(0x288) != SE_PACK1 || se_rd(0x254) != 0)
		return -3;
	if ((se_rd(SE_TX_COUNT) & 0xfffffffu) || (se_rd(SE_RX_COUNT) & 0x1ffffffu))
		return -4;
	return 0;
}

static void se_abort(void)
{
	ts.aborts++;
	se_wr(SE_CTRL, 2);		/* abort the M command, release a held bus */
	int done = 0;
	for (unsigned i = 0; i < 5000; i++) {
		if (se_rd(SE_IRQ) & (1u << 5)) {
			done = 1;
			break;
		}
		udelay(1);
	}
	if (!done || !wait_clear(SE + SE_STATUS, 1u))
		st.dead = 1;
	for (unsigned i = 0; i < 64 && (se_rd(SE_RX_COUNT) & 0x1ffffffu); i++)
		(void)se_rd(SE_RX);
	se_wr(SE_IRQ_CLR, 0xffffffffu);
	if (se_rd(SE_TX_COUNT) & 0xfffffffu)
		st.dead = 1;
}

static uint32_t se_irq(void)
{
	st.irq_last = se_rd(SE_IRQ);
	st.irq_seen |= st.irq_last;
	return st.irq_last;
}

/* One FIFO message: a write of up to 3 bytes or a read of up to 90 (as Linux i2c-qcom-geni, FIFO mode). */
static int msg(const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr, int stretch)
{
	st.sent = st.got = 0;
	if (st.dead || nt > 3 || nr > 90 || (nt && nr) || (!nt && !nr))
		return E_IO;
	if (!wait_clear(SE + SE_STATUS, 1u)) {
		st.dead = 1;
		return E_BUSY;
	}
	se_wr(SE_IRQ_CLR, 0xffffffffu);
	se_wr(SE_TX_WM, nt ? 1u : 0u);
	se_wr(nr ? SE_RX_LEN : SE_TX_LEN, nr ? nr : nt);
	se_wr(SE_CMD, ((nr ? 2u : 1u) << 27) | ((uint32_t)ADDR << 9) | (stretch ? 4u : 0u));
	int err = E_TIMEDOUT;
	for (unsigned i = 0; i < 20000; i++) {
		uint32_t irq = se_irq();
		if (irq & SE_ERRORS) {
			err = (irq & SE_NACK) ? E_NXIO : E_IO;
			for (unsigned j = 0; j < 5000 && !(irq & SE_DONE); j++) {
				udelay(1);
				irq = se_irq();
			}
			if ((irq & SE_DONE) && !(se_rd(SE_STATUS) & 1u) && !(se_rd(SE_TX_COUNT) & 0xfffffffu) &&
			    !(se_rd(SE_RX_COUNT) & 0x1ffffffu)) {
				se_wr(SE_IRQ_CLR, irq);
				return err;
			}
			break;
		}
		if (nt && !st.sent && (irq & SE_TX_WM_IRQ)) {
			uint32_t word = 0;
			for (unsigned j = 0; j < nt; j++)
				word |= (uint32_t)tx[j] << (8u * j);
			se_wr(SE_TX, word);
			st.sent = nt;
			se_wr(SE_TX_WM, 0);
		}
		uint32_t count = se_rd(SE_RX_COUNT) & 0x1ffffffu;
		if (count > 64 || count > (nr - st.got + 3u) / 4u) {
			err = E_IO;
			break;
		}
		while (count--) {
			uint32_t word = se_rd(SE_RX);
			for (unsigned j = 0; j < 4 && st.got < nr; j++)
				rx[st.got++] = (uint8_t)(word >> (8u * j));
		}
		if (irq & SE_DONE) {		/* checked after draining RX: the last short word is not lost */
			irq = se_irq();
			if (irq & SE_ERRORS)
				continue;
			se_wr(SE_IRQ_CLR, irq);
			if (st.got == nr && st.sent == nt)
				return 0;
			err = E_IO;
			break;
		}
		se_wr(SE_IRQ_CLR, irq & (SE_RX_WM_IRQ | SE_RX_LAST | SE_TX_WM_IRQ));
		udelay(1);
	}
	se_abort();
	return err;
}

/* 16-bit register pointer write (bus held: STOP_STRETCH), then a repeated-START read */
static int reg_read(uint16_t reg, uint8_t *buf, unsigned len)
{
	uint8_t ptr[2] = { (uint8_t)(reg >> 8), (uint8_t)reg };
	int e = msg(ptr, 2, 0, 0, 1);
	if (e)
		return e;
	return msg(0, 0, buf, len, 0);
}

static int ack(void)
{
	static const uint8_t a[3] = { EVENT_REG >> 8, EVENT_REG & 0xffu, 0 };
	return msg(a, 3, 0, 0, 0);
}

int touch_prepare(struct touch_info *ti)
{
	memset(ti, 0, sizeof(*ti));
	memset(&st, 0, sizeof(st));
	memset(&ts, 0, sizeof(ts));
	ti->stage = 1;
	if ((ti->err = clocks(ti)))
		return ti->err;
	ti->stage = 2;
	if ((ti->err = se_init(ti)))
		return ti->err;
	ti->stage = 3;
	gpio(PIN_IRQ, 0, 3, 3, 0, 0);		/* IRQ: input, pull-up */
	gpio(PIN_RST, 0, 3, 3, 1, 0);		/* held in reset while the rails come up */
	return 0;
}

int touch_start(struct touch_info *ti)
{
	ti->stage = 4;
	gpio(PIN_VDD, 0, 0, 0, 1, 1);		/* board digital power enable */
	delay_ms(10);
	gpio(PIN_SDA, 1, 0, 0, 0, 0);		/* qup SDA/SCL function */
	gpio(PIN_SCL, 1, 0, 0, 0, 0);
	gpio(PIN_RST, 0, 3, 3, 1, 0);		/* vendor dev_confirm: reset low 2 ms, then high */
	delay_ms(2);
	gpio(PIN_RST, 0, 3, 3, 1, 1);
	delay_ms(300);
	ti->stage = 5;
	uint8_t id[32];
	memset(id, 0, sizeof(id));
	if ((ti->err = reg_read(PID_REG, id, sizeof(id))))
		return ti->err;
	memcpy(ti->pid, id, 4);
	memcpy(ti->fw, id + 8, 4);
	ti->stage = 6;
	if (memcmp(id, "9896", 4))
		return ti->err = -20;
	return 0;
}

static unsigned be16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }

static int csum_ok(const uint8_t *b, unsigned len)
{
	unsigned s = 0;
	for (unsigned i = 0; i + 2 < len; i++)
		s += b[i];
	return (s & 0xffffu) == be16(b + len - 2);
}

static int frame(void)
{
	uint8_t b[90];
	int e = reg_read(EVENT_REG, b, HEAD_LEN);
	if (e)
		return e;
	if (!(b[0] & 0x80u))
		return 1;			/* no new frame */
	if (!csum_ok(b, HEAD_LEN)) {
		ts.bad_sum++;
		return E_IO;
	}
	unsigned n = b[2] & 15u;
	if (n > TOUCH_MAXP) {
		ack();
		return E_IO;
	}
	if (n) {
		if ((e = reg_read(EVENT_REG + HEAD_LEN, b + HEAD_LEN, n * POINT_LEN + 2u)))
			return e;
		if (!csum_ok(b + HEAD_LEN, n * POINT_LEN + 2u)) {
			ts.bad_sum++;
			ack();
			return E_IO;
		}
	}
	struct touch_point p[TOUCH_MAXP];
	uint32_t mask = 0;
	for (unsigned i = 0; i < n; i++) {
		const uint8_t *q = b + HEAD_LEN + i * POINT_LEN;
		unsigned id = q[0] >> 4, x = be16(q + 2), y = be16(q + 4);
		if ((q[0] & 15u) == 1u || (q[0] & 15u) == 3u || id >= TOUCH_MAXP || (mask & (1u << id)) ||
		    x >= TOUCH_W || y >= TOUCH_H) {
			ack();
			return E_IO;
		}
		mask |= 1u << id;
		p[i].id = (uint8_t)id, p[i].x = (uint16_t)x, p[i].y = (uint16_t)y;
	}
	if ((e = ack()))
		return e;
	memcpy(st.cur, p, n * sizeof(p[0]));
	st.ncur = (int)n;
	st.active = mask;
	ts.frames++;
	return 0;
}

int touch_poll(struct touch_point *p, int max)
{
	if (st.dead)
		return E_BUSY;
	st.polls++;
	int pending = !(rd32(TLMM + GPIO_IO(PIN_IRQ)) & 1u);	/* idle high, low = report pending */
	if (pending || (st.active && st.polls % 10u == 0) || st.polls % 100u == 0) {
		int e = frame();
		if (e < 0) {
			ts.errors++;
			if (e == E_NXIO)
				ts.nacks++;
			if (e == E_TIMEDOUT)
				ts.timeouts++;
			return e;
		}
	}
	int n = st.ncur < max ? st.ncur : max;
	memcpy(p, st.cur, (size_t)n * sizeof(*p));
	return n;
}
