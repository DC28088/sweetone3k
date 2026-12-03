/*
 * WCN3990 Bluetooth controller from bare metal (see bt.h). Sequence as observed working on this phone in ios-sweet
 * (xnu patch 0154 with sweetbtfast=1 sweetbtibs=1): clocks for QUP0 SE3, TLMM pins 38-41 to qup03, GENI UART in FIFO
 * mode, rails L10A/L1C/L2C/L10C on over RPMh, power-off pulse 0xc0 at 2400 baud, power-on pulse 0xfc at 115200,
 * QCA version, baud change to the operating speed, rampatch (crbtfw21.tlv) and NVM (crnv21.bin, HCI tag: IBS bit
 * and baud code in data[2]) in 243-byte vendor segments, HCI Reset, Read Local Version, Read BD_ADDR.
 * Everything is polled. Interrupt-free, single core.
 */
#include "bt.h"
#include "sys.h"
#include "fb.h"
#include "rpmh.h"
#include <string.h>

#define GCC		0x00100000UL
#define TLMM_S		0x03d00000UL		/* TLMM south tile: GPIO 38-41 */
#define SE		0x0088c000UL		/* QUP0 SE3 (hsuart0) */
#define QUP0		0x008c0000UL		/* QUP wrapper 0: HW version at +4 */

/* GCC (gcc-sm7150.c, same layout as sdm845) */
#define GCC_VOTE	0x5200cu
#define VOTE_BITS	((1u << 6) | (1u << 7) | (1u << 13))	/* wrap0 m_ahb, s_ahb, s3 */
#define CBCR_M_AHB	0x17004u
#define CBCR_S_AHB	0x17008u
#define CBCR_S3		0x173c0u
#define RCG		0x173c4u		/* wrap0 s3 clock source: CMD, CFG +4, M +8, N +c, D +10, DFS +14 */
#define XO_HZ		19200000ull
#define GPLL0_HZ	600000000ull

/* GENI SE (qcom-geni-se.h, qcom_geni_serial.c) */
#define SE_FORCE_DEFAULT	0x020u
#define SE_OUTPUT_CTRL		0x024u
#define SE_CGC_CTRL		0x028u
#define SE_STATUS		0x040u
#define SE_M_CLK_CFG		0x048u
#define SE_S_CLK_CFG		0x04cu
#define SE_FW_REV		0x068u
#define SE_CLK_SEL		0x07cu
#define SE_BYTE_GRAN		0x254u
#define SE_DMA_MODE_EN		0x258u
#define SE_TX_TRANS_CFG		0x25cu
#define SE_TX_PACKING0		0x260u
#define SE_TX_PACKING1		0x264u
#define SE_TX_WORD_LEN		0x268u
#define SE_TX_STOP_LEN		0x26cu
#define SE_TX_TRANS_LEN		0x270u
#define SE_RX_TRANS_CFG		0x280u
#define SE_RX_PACKING0		0x284u
#define SE_RX_PACKING1		0x288u
#define SE_RX_WORD_LEN		0x28cu
#define SE_RX_STALE		0x294u
#define SE_TX_PARITY		0x2a4u
#define SE_RX_PARITY		0x2a8u
#define SE_MANUAL_RFR		0x2acu
#define SE_M_CMD0		0x600u
#define SE_M_CMD_CTRL		0x604u
#define SE_M_IRQ_STATUS		0x610u
#define SE_M_IRQ_CLEAR		0x618u
#define SE_S_CMD0		0x630u
#define SE_S_CMD_CTRL		0x634u
#define SE_S_IRQ_STATUS		0x640u
#define SE_S_IRQ_CLEAR		0x648u
#define SE_TX_FIFO		0x700u
#define SE_RX_FIFO		0x780u
#define SE_RX_FIFO_STATUS	0x804u
#define SE_TX_WM		0x80cu
#define SE_RX_WM		0x810u
#define SE_RX_RFR_WM		0x814u
#define SE_GENI_IOS		0x908u
#define SE_DMA_TX_IRQ_CLR	0xc44u
#define SE_DMA_RX_IRQ_CLR	0xd44u
#define SE_GSI_EVENT_EN		0xe18u
#define SE_IRQ_EN		0xe1cu
#define SE_HW_PARAM_0		0xe24u
#define SE_HW_PARAM_1		0xe28u
#define SE_DMA_GENERAL_CFG	0xe30u
#define PROTO_UART		2u
#define M_CMD_DONE		(1u << 0)
#define M_CMD_ABORT		(1u << 5)
#define S_CMD_DONE		(1u << 0)
#define S_RX_ERR		((1u << 24) | (1u << 25))
#define S_RX_EVENTS		(S_CMD_DONE | S_RX_ERR | (1u << 26) | (1u << 27))
#define CTS_MASK		(1u << 1)	/* TX_TRANS_CFG: set = ignore CTS */
#define ST_M_ACTIVE		(1u << 0)
#define ST_S_ACTIVE		(1u << 12)

#define PULSE_ON	0xfcu
#define PULSE_OFF	0xc0u
#define IBS_WAKE_ACK	0xfcu
#define IBS_WAKE_IND	0xfdu
#define IBS_SLEEP_IND	0xfeu

/* QCA vendor (btqca.h) */
#define EDL_PATCH_CMD		0xfc00u
#define EDL_VER_REQ		0x19u
#define EDL_TLV_REQ		0x1eu
#define EDL_SET_BAUD		0xfc48u
#define TLV_SEG			243u
#define EDL_CMD_REQ_RES_EVT	0x00u
#define EDL_APP_VER_RES_EVT	0x02u
#define EDL_TLV_DNLD_RES_EVT	0x04u
#define TAG_HCI			17u
#define TAG_DEEP_SLEEP		27u

#define BT_ACLQ		32		/* queued complete ACL packets */
#define BT_ACL_MAX	1024		/* largest ACL payload accepted from the controller */
#define E_IO		-5
#define E_TIMEDOUT	-110

static const struct { unsigned pin, pull; const char *role; } pins[4] = {
	{ 38, 1, "CTS" }, { 39, 0, "RFR" }, { 40, 0, "TX" }, { 41, 3, "RX" },	/* pull: 1 down, 0 none, 3 up */
};
static const struct { const char *name; unsigned mv; } rails[4] = {
	{ "ldoa10", 1800 }, { "ldoc1", 1800 }, { "ldoc2", 1304 }, { "ldoc10", 3312 },	/* io, xtal, core, pa */
};

/* gcc ftbl_gcc_qupv3_wrap0_s0_clk_src (non-DFS path); hid = 2 * div - 1 */
static const struct row { uint32_t hz; uint8_t src, hid; uint16_t m, n; } ftbl[] = {
	{ 7372800, 6, 1, 384, 15625 }, { 14745600, 6, 1, 768, 15625 }, { 19200000, 0, 1, 0, 0 },
	{ 29491200, 6, 1, 1536, 15625 }, { 32000000, 6, 1, 8, 75 }, { 48000000, 6, 1, 4, 25 },
	{ 64000000, 6, 1, 16, 75 }, { 80000000, 6, 1, 4, 15 }, { 96000000, 6, 1, 8, 25 },
	{ 100000000, 6, 5, 0, 0 }, { 102400000, 6, 1, 128, 375 }, { 112000000, 6, 1, 28, 75 },
	{ 117964800, 6, 1, 6144, 15625 }, { 120000000, 6, 4, 0, 0 }, { 128000000, 1, 1, 16, 75 },
};
#define NFTBL	(sizeof(ftbl) / sizeof(ftbl[0]))

static struct {
	struct bt_info *bi;
	unsigned os, baud, tx_chunk, rcg_row, dfs;
	uint64_t dfs_hz[8];
	uint8_t rxq[2048];			/* complete events only, each as 04 code len params */
	unsigned rxn, ev_cc, ev_other;
	unsigned fr_type, fr_need, fr_have;	/* H4 framer: 0 idle, 4 event, 2 ACL */
	uint8_t fr[4 + 1100];
	uint8_t aclq[BT_ACLQ][4 + BT_ACL_MAX];	/* complete ACL packets: handle/flags le16, len le16, data */
	unsigned acl_head, acl_tail;
	unsigned acl_credits, acl_mtu;
	int asleep, ack_pending, nowake, ibs_log;
	unsigned extra_us;
} b;
static struct bt_stats st;
static uint8_t nvm_copy[16384];

const struct bt_stats *bt_stats(void) { return &st; }

static void udelay(unsigned us)
{
	uint64_t t = ticks(), n = (uint64_t)us * tick_hz() / 1000000u;
	while (ticks() - t < n)
		;
}
static uint32_t se_rd(uint32_t o) { return rd32(SE + o); }
static void se_wr(uint32_t o, uint32_t v) { dsb(); wr32(SE + o, v); dsb(); }
static uint32_t gcc_rd(uint32_t o) { return rd32(GCC + o); }
static void gcc_wr(uint32_t o, uint32_t v) { dsb(); wr32(GCC + o, v); dsb(); }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static void hex(const char *what, const uint8_t *p, unsigned n)
{
	kprintf("BT %s:", what);
	for (unsigned i = 0; i < n && i < 40; i++)
		kprintf(" %02x", p[i]);
	kprintf("%s\n", n > 40 ? " ..." : "");
}

/* ---------------------------------------------------------------- clocks, pins, rails */

static int branch_on(uint32_t cbcr)
{
	for (unsigned i = 0; i < 2000; i++) {
		if (!(gcc_rd(cbcr) & (1u << 31)))
			return 1;
		udelay(10);
	}
	return 0;
}

static uint64_t gpll0_main = GPLL0_HZ, gpll0_even = GPLL0_HZ / 2;

static int gpll0_check(struct bt_info *bi)
{
	uint32_t mode = gcc_rd(0x0), l = gcc_rd(0x4), user = gcc_rd(0xc), frac = gcc_rd(0x38) & 0xffffu;
	unsigned pd = (user >> 8) & 0xf, div = pd == 0 ? 1 : pd == 1 ? 2 : pd == 3 ? 4 : pd == 7 ? 8 : 0;
	uint64_t main_hz = XO_HZ * (l & 0xffffu) + ((XO_HZ * frac) >> 16), even = div ? main_hz / div : 0;
	bi->gpll0_hz = main_hz, bi->gpll0_even_hz = even;
	kprintf("BT GPLL0: MODE %x L %u FRAC %x USER %x -> %lu HZ, EVEN %lu HZ\n", mode, l, frac, user,
		(unsigned long)main_hz, (unsigned long)even);
	if (!(mode & (1u << 31)))
		return 0;
	if (main_hz < GPLL0_HZ - GPLL0_HZ / 1000 || main_hz > GPLL0_HZ + GPLL0_HZ / 1000 ||
	    even < GPLL0_HZ / 2 - GPLL0_HZ / 2000 || even > GPLL0_HZ / 2 + GPLL0_HZ / 2000)
		return 0;
	gpll0_main = main_hz, gpll0_even = even;
	return 1;
}

static uint64_t parent_hz(unsigned src) { return src == 0 ? XO_HZ : src == 1 ? gpll0_main : src == 6 ? gpll0_even : 0; }

static uint64_t dfs_level_hz(unsigned lvl)
{
	uint32_t cfg = gcc_rd(RCG + 0x1c + 0x24 * lvl), m = gcc_rd(RCG + 0x20 + 0x24 * lvl), nr = gcc_rd(RCG + 0x24 + 0x24 * lvl);
	uint64_t p = parent_hz((cfg >> 8) & 7);
	if (!p || cfg == 0xffffffffu)
		return 0;
	uint64_t hz = p * 2 / ((cfg & 0x1f) + 1);
	if (((cfg >> 12) & 3) && m) {
		uint32_t n = (~nr + m) & 0xffffu;
		if (!n)
			return 0;
		hz = hz * m / n;
	}
	return hz;
}

static void pins_uart(void)
{
	for (unsigned i = 0; i < 4; i++) {
		uintptr_t a = TLMM_S + (uintptr_t)pins[i].pin * 0x1000u;
		uint32_t was = rd32(a), v = (was & ~0x1ffu) | (1u << 2) | pins[i].pull;	/* func qup03 = 1, 2 mA */
		wr32(a, v);
		dsb();
		kprintf("BT GPIO %u (%s): %x -> %x\n", pins[i].pin, pins[i].role, was, rd32(a));
	}
}

static int rails_on(void)
{
	for (unsigned i = 0; i < 4; i++) {
		uint32_t addr, ao, al;
		if (rpmh_lookup(rails[i].name, &addr, &ao, &al)) {
			kprintf("BT RAIL %s: NOT IN CMD-DB\n", rails[i].name);
			return -1;
		}
		/* voltage, mode (HPM), enable; never an off vote (it would drop ABL's vote too) */
		int r1 = rpmh_write(addr + 0, rails[i].mv, 200), r2 = rpmh_write(addr + 8, 7, 200),
		    r3 = rpmh_write(addr + 4, 1, 200);
		kprintf("BT RAIL %s @%x: %u MV HPM ON (RC %d %d %d)\n", rails[i].name, addr, rails[i].mv, r1, r2, r3);
		if (r1 || r2 || r3)
			return -2;
		delay_ms(2);
	}
	delay_ms(10);
	return 0;
}

/* ---------------------------------------------------------------- UART */

static void packing(void)
{
	uint32_t cfg[4];
	for (int i = 0; i < 4; i++)
		cfg[i] = ((uint32_t)(i * 8) << 5) | (7u << 1);
	cfg[3] |= 1u;
	uint32_t c0 = cfg[0] | (cfg[1] << 10), c1 = cfg[2] | (cfg[3] << 10);
	se_wr(SE_TX_PACKING0, c0), se_wr(SE_TX_PACKING1, c1);
	se_wr(SE_RX_PACKING0, c0), se_wr(SE_RX_PACKING1, c1);
	se_wr(SE_BYTE_GRAN, 0);
}

static void rx_start(void)
{
	b.fr_type = 0;
	se_wr(SE_S_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_S_CMD0, 1u << 27);			/* UART_START_READ */
}

static void rx_stop(void)
{
	if (se_rd(SE_STATUS) & ST_S_ACTIVE) {
		se_wr(SE_S_CMD_CTRL, 1u << 2);		/* cancel */
		for (unsigned i = 0; i < 2000 && (se_rd(SE_STATUS) & ST_S_ACTIVE); i++)
			udelay(10);
		if (se_rd(SE_STATUS) & ST_S_ACTIVE) {
			se_wr(SE_S_CMD_CTRL, 1u << 1);	/* abort */
			for (unsigned i = 0; i < 2000 && (se_rd(SE_STATUS) & ST_S_ACTIVE); i++)
				udelay(10);
		}
	}
	se_wr(SE_S_IRQ_CLEAR, 0xffffffffu);
}

static void flow(int hw)
{
	uint32_t v = se_rd(SE_TX_TRANS_CFG);
	se_wr(SE_TX_TRANS_CFG, hw ? (v & ~CTS_MASK) : (v | CTS_MASK));
}

static int pick_row(unsigned baud, unsigned *div)
{
	uint64_t unit = (uint64_t)baud * b.os;
	for (unsigned i = 0; i < NFTBL; i++)
		if (ftbl[i].hz >= unit && ftbl[i].hz % unit == 0 && ftbl[i].hz / unit <= 4095) {
			*div = (unsigned)(ftbl[i].hz / unit);
			return (int)i;
		}
	return -1;
}

static int rcg_set_row(unsigned r)
{
	const struct row *f = &ftbl[r];
	uint32_t cfg = (gcc_rd(RCG + 4) & ~(0x1fu | (7u << 8) | (3u << 12) | (1u << 20))) | f->hid | ((uint32_t)f->src << 8);
	if (f->n) {
		if (f->m != f->n)
			cfg |= 2u << 12;		/* dual edge */
		gcc_wr(RCG + 8, f->m);
		gcc_wr(RCG + 0xc, ~(uint32_t)(f->n - f->m) & 0xffffu);
		gcc_wr(RCG + 0x10, ~(uint32_t)f->n & 0xffffu);
	}
	gcc_wr(RCG + 4, cfg);
	gcc_wr(RCG, gcc_rd(RCG) | 1u);			/* UPDATE */
	for (unsigned i = 0; i < 2000 && (gcc_rd(RCG) & 1u); i++)
		udelay(10);
	if (gcc_rd(RCG) & 1u)
		return 0;
	return branch_on(CBCR_S3);
}

/* qcom_geni_serial set_termios: a clock that divides baud * oversampling exactly, and the SE divider */
static int set_baud(unsigned baud)
{
	uint64_t unit = (uint64_t)baud * b.os;
	unsigned div = 0, sel = 0;
	uint64_t hz = 0;
	if (b.dfs) {
		int lvl = -1;
		for (unsigned l = 0; l < 8 && lvl < 0; l++)
			if (b.dfs_hz[l] >= unit && b.dfs_hz[l] % unit == 0 && b.dfs_hz[l] / unit <= 4095)
				lvl = (int)l, div = (unsigned)(b.dfs_hz[l] / unit), hz = b.dfs_hz[l];
		if (lvl < 0) {
			kprintf("BT BAUD %u: NO DFS LEVEL FITS\n", baud);
			return 0;
		}
		sel = (unsigned)lvl;
	} else {
		int r = pick_row(baud, &div);
		if (r < 0) {
			kprintf("BT BAUD %u: NO CLOCK ROW FITS\n", baud);
			return 0;
		}
		if (b.rcg_row != (unsigned)r && !rcg_set_row((unsigned)r)) {
			kprintf("BT BAUD %u: RCG ROW %d FAILED (CMD %x)\n", baud, r, gcc_rd(RCG));
			return 0;
		}
		b.rcg_row = (unsigned)r;
		hz = ftbl[r].hz;
	}
	rx_stop();
	se_wr(SE_CLK_SEL, sel);
	se_wr(SE_M_CLK_CFG, (div << 4) | 1u);
	se_wr(SE_S_CLK_CFG, (div << 4) | 1u);
	b.baud = baud;
	if (b.bi)
		b.bi->baud = baud;
	kprintf("BT UART %u BAUD: %lu HZ (%s %u) / DIV %u / OS %u\n", baud, (unsigned long)hz, b.dfs ? "DFS LEVEL" : "ROW",
		b.dfs ? sel : b.rcg_row, div, b.os);
	return 1;
}

/* H4 framer. In-band sleep bytes are only valid between packets. Complete events go to the event queue
 * (Number Of Completed Packets is consumed here: ACL credits), complete ACL packets to the ACL queue. */
static void frame_done(void)
{
	if (b.fr_type == 4) {
		unsigned n = 1 + b.fr_have;
		if (b.fr[0] == 0x13 && b.fr_have >= 3) {	/* Number Of Completed Packets */
			for (unsigned i = 0, k = b.fr[2]; i < k && 3 + 4 * i + 3 < b.fr_have; i++)
				b.acl_credits += le16(b.fr + 3 + 4 * i + 2);
			return;
		}
		if (b.rxn + n > sizeof(b.rxq)) {
			st.ev_dropped++;
			return;
		}
		b.rxq[b.rxn] = 0x04;
		memcpy(b.rxq + b.rxn + 1, b.fr, b.fr_have);
		b.rxn += n;
	} else {
		if (b.acl_head - b.acl_tail >= BT_ACLQ) {
			st.acl_dropped++;
			return;
		}
		memcpy(b.aclq[b.acl_head % BT_ACLQ], b.fr, b.fr_have);
		b.acl_head++;
		st.acl_rx++;
	}
}

static void rx_feed(uint8_t c)
{
	if (b.fr_type == 0) {
		if (c >= IBS_WAKE_ACK && c <= IBS_SLEEP_IND) {
			if (c == IBS_SLEEP_IND)
				b.asleep = 1, st.ibs_sleep++;
			else {
				b.asleep = 0;
				if (c == IBS_WAKE_IND)
					b.ack_pending = 1, st.ibs_wake_rx++;
			}
			if (b.ibs_log < 12) {
				b.ibs_log++;
				kprintf("BT IBS: RX %s\n", c == IBS_SLEEP_IND ? "SLEEP_IND" : c == IBS_WAKE_IND ? "WAKE_IND" : "WAKE_ACK");
			}
			return;
		}
		if (c == 0x04 || c == 0x02)
			b.fr_type = c, b.fr_have = 0, b.fr_need = c == 0x04 ? 2 : 4;
		else
			st.garbage++;
		return;
	}
	b.fr[b.fr_have++] = c;
	if (b.fr_have < b.fr_need)
		return;
	if (b.fr_have == (b.fr_type == 0x04 ? 2u : 4u)) {	/* header complete: add the payload length */
		unsigned len = b.fr_type == 0x04 ? b.fr[1] : le16(b.fr + 2);
		if (b.fr_type == 0x02 && len > BT_ACL_MAX) {
			st.garbage++;
			b.fr_type = 0;
			return;
		}
		b.fr_need += len;
		if (len)
			return;
	}
	frame_done();
	b.fr_type = 0;
}

static void rx_poll(void)
{
	uint32_t irq = se_rd(SE_S_IRQ_STATUS), fs = se_rd(SE_RX_FIFO_STATUS);
	if (irq & S_RX_EVENTS) {
		if (irq & S_RX_ERR)
			st.rx_fifo_err++;
		se_wr(SE_S_IRQ_CLEAR, irq);
		if ((irq & S_CMD_DONE) && !(se_rd(SE_STATUS) & ST_S_ACTIVE))
			se_wr(SE_S_CMD0, 1u << 27);	/* re-arm after a stale / last-word completion */
	}
	uint32_t words = fs & 0x1ffffffu;
	if (!words)
		return;
	uint32_t bytes = 4 * (words - 1), lastv = (fs >> 28) & 7;
	bytes += ((fs >> 31) && lastv) ? lastv : 4;
	st.rx_bytes += bytes;
	for (uint32_t w = 0; w < words; w++) {
		uint32_t v = se_rd(SE_RX_FIFO);
		for (unsigned k = 0; k < 4 && bytes; k++, bytes--)
			rx_feed((uint8_t)(v >> (8 * k)));
	}
}

static int tx(const uint8_t *p, unsigned len)
{
	if (!len || len > b.tx_chunk)
		return 0;
	for (unsigned i = 0; i < 1000 && (se_rd(SE_STATUS) & ST_M_ACTIVE); i++)
		udelay(10);
	se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_TX_WM, 2);
	se_wr(SE_TX_TRANS_LEN, len);
	se_wr(SE_M_CMD0, 1u << 27);			/* UART_START_TX */
	for (unsigned i = 0; i < len; i += 4) {
		uint32_t w = 0;
		for (unsigned k = 0; k < 4 && i + k < len; k++)
			w |= (uint32_t)p[i + k] << (8 * k);
		se_wr(SE_TX_FIFO, w);
	}
	/* 12 bit times per byte + 50 ms (+ slack while the controller holds CTS) */
	uint64_t us = (uint64_t)len * 12 * 1000000u / (b.baud ? b.baud : 115200) + 50000 + b.extra_us, t0 = ticks();
	while (!(se_rd(SE_M_IRQ_STATUS) & M_CMD_DONE)) {
		if ((ticks() - t0) * 1000000u / tick_hz() > us) {
			se_wr(SE_M_CMD_CTRL, 1u << 1);	/* abort */
			for (unsigned i = 0; i < 1000 && !(se_rd(SE_M_IRQ_STATUS) & M_CMD_ABORT); i++)
				udelay(10);
			se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
			kprintf("BT UART TX OF %u BYTES TIMED OUT (IOS %x)\n", len, se_rd(SE_GENI_IOS));
			st.timeouts++;
			return 0;
		}
		rx_poll();				/* keep the RX FIFO drained while sending */
	}
	se_wr(SE_M_IRQ_CLEAR, M_CMD_DONE);
	return 1;
}

static int tx_buf(const uint8_t *p, unsigned len)
{
	while (len) {
		unsigned n = len < b.tx_chunk ? len : b.tx_chunk;
		if (!tx(p, n))
			return 0;
		p += n, len -= n;
		rx_poll();
	}
	return 1;
}

static void pulse(uint8_t c)
{
	rx_stop();
	flow(0);
	tx(&c, 1);
	delay_ms(c == PULSE_ON ? 100 : 10);
	rx_start();
	b.rxn = 0;
}

/* ---------------------------------------------------------------- in-band sleep, HCI */

static void ibs_service(void)
{
	if (b.ack_pending) {
		uint8_t c = IBS_WAKE_ACK;
		b.ack_pending = 0;
		tx(&c, 1);
		st.ibs_ack_tx++;
	}
}

/* wake a sleeping controller before a packet: 0xfd, wait up to 100 ms for 0xfc (or its own 0xfd), 3 tries */
static void ibs_wake(void)
{
	if (!b.asleep || b.nowake)
		return;
	for (unsigned a = 0; a < 3 && b.asleep; a++) {
		uint8_t c = IBS_WAKE_IND;
		tx(&c, 1);
		st.ibs_wake_tx++;
		for (uint64_t t = ticks(); b.asleep && ms_since(t) < 100;)
			rx_poll();
	}
	if (b.asleep) {
		st.wake_fail++;
		b.asleep = 0;
		kprintf("BT IBS: NO ANSWER TO 3 WAKE ATTEMPTS, SENDING ANYWAY\n");
	}
	ibs_service();
}

void bt_poll(void)
{
	rx_poll();
	ibs_service();
}

int bt_event(uint8_t *out, unsigned max)
{
	bt_poll();
	if (b.rxn < 3)
		return 0;
	unsigned el = b.rxq[2], n = 2 + el;
	if (n > max)
		n = max;
	memcpy(out, b.rxq + 1, n);
	memmove(b.rxq, b.rxq + 3 + el, b.rxn - 3 - el);
	b.rxn -= 3 + el;
	return (int)n;
}

int bt_acl_recv(uint8_t *out)
{
	bt_poll();
	if (b.acl_tail == b.acl_head)
		return 0;
	const uint8_t *q = b.aclq[b.acl_tail % BT_ACLQ];
	unsigned n = 4 + le16(q + 2);
	memcpy(out, q, n);
	b.acl_tail++;
	return (int)n;
}

int bt_acl_send(uint16_t handle, int first, const uint8_t *d, unsigned len)
{
	static uint8_t pkt[5 + BT_ACL_MAX];
	if (len > b.acl_mtu || len > BT_ACL_MAX)
		return E_IO;
	for (uint64_t t = ticks(); !b.acl_credits; ) {
		bt_poll();
		if (ms_since(t) > 2000) {
			st.timeouts++;
			return E_TIMEDOUT;
		}
	}
	ibs_service();
	ibs_wake();
	uint16_t h = (uint16_t)((handle & 0x0fffu) | (first ? 0x2000u : 0x1000u));	/* PB 10 first (flushable), 01 continuation */
	pkt[0] = 0x02, pkt[1] = (uint8_t)h, pkt[2] = (uint8_t)(h >> 8), pkt[3] = (uint8_t)len, pkt[4] = (uint8_t)(len >> 8);
	memcpy(pkt + 5, d, len);
	if (!tx_buf(pkt, 5 + len))
		return E_IO;
	b.acl_credits--;
	st.acl_tx++;
	return 0;
}

int bt_acl_config(unsigned *mtu, unsigned *credits)
{
	uint8_t r[64];
	unsigned n = 0;
	int e = bt_hci_cmd(0x1005, 0, 0, r, &n, 1000);	/* Read_Buffer_Size */
	if (e || r[0] != 0x0e || n < 13 || r[5])
		return e ? e : E_IO;
	b.acl_mtu = le16(r + 6), b.acl_credits = le16(r + 9);
	*mtu = b.acl_mtu, *credits = b.acl_credits;
	return 0;
}

static int hci_send(uint16_t op, const uint8_t *par, unsigned plen)
{
	static uint8_t pkt[4 + 255];
	if (plen > 255)
		return 0;
	ibs_service();
	ibs_wake();
	pkt[0] = 0x01, pkt[1] = (uint8_t)op, pkt[2] = (uint8_t)(op >> 8), pkt[3] = (uint8_t)plen;
	if (plen)
		memcpy(pkt + 4, par, plen);
	st.tx_pkts++;
	return tx_buf(pkt, 4 + plen);
}

static void rxq_drop(unsigned n)
{
	if (n >= b.rxn) {
		b.rxn = 0;
		return;
	}
	memmove(b.rxq, b.rxq + n, b.rxn - n);
	b.rxn -= n;
}

#define W_CC	1u	/* Command Complete / Status for the opcode */
#define W_VSE	2u	/* vendor event 0xff */

static int hci_wait(uint16_t op, unsigned want, uint8_t *rsp, unsigned *rlen, unsigned timeout_ms)
{
	uint64_t t0 = ticks();
	do {
		rx_poll();
		ibs_service();
		unsigned pos = 0;
		while (pos < b.rxn) {
			if (b.rxq[pos] != 0x04) {
				pos++;
				continue;
			}
			if (pos + 3 > b.rxn)
				break;
			unsigned el = b.rxq[pos + 2];
			if (pos + 3 + el > b.rxn)
				break;
			uint8_t ev = b.rxq[pos + 1];
			const uint8_t *d = &b.rxq[pos + 3];
			int match = ((want & W_CC) && ((ev == 0x0e && el >= 3 && le16(d + 1) == op) ||
						       (ev == 0x0f && el >= 4 && le16(d + 2) == op))) ||
				    ((want & W_VSE) && ev == 0xff);
			if (match) {
				unsigned n = el + 2 < 64 ? el + 2 : 64;
				rsp[0] = ev, rsp[1] = (uint8_t)el;
				memcpy(rsp + 2, d, n - 2);
				*rlen = n;
				memmove(b.rxq + pos, b.rxq + pos + 3 + el, b.rxn - pos - 3 - el);
				b.rxn -= 3 + el;
				return 0;
			}
			pos += 3 + el;
		}
	} while (ms_since(t0) < timeout_ms);
	if (b.rxn) {
		hex("UNMATCHED RX AT TIMEOUT", b.rxq, b.rxn);
		st.garbage++;
	}
	st.timeouts++;
	return E_TIMEDOUT;
}

int bt_hci_cmd(uint16_t op, const uint8_t *par, unsigned plen, uint8_t *rsp, unsigned *rlen, unsigned timeout_ms)
{
	unsigned want = W_CC | ((op >> 10) == 0x3f ? W_VSE : 0u);
	for (unsigned a = 1; a <= 3; a++) {
		unsigned sleeps = st.ibs_sleep;
		if (!hci_send(op, par, plen))
			return E_IO;
		int e = hci_wait(op, want, rsp, rlen, a == 3 ? timeout_ms : (timeout_ms < 500 ? timeout_ms : 500));
		if (!e)
			return 0;
		if (a == 3 || (!b.asleep && st.ibs_sleep == sleeps))	/* not a sleep race: wait the rest */
			return a == 3 ? e : hci_wait(op, want, rsp, rlen, timeout_ms > 500 ? timeout_ms - 500 : 1);
		kprintf("BT CMD %04x: NO REPLY AND THE CONTROLLER SLEPT: WAKE AND RESEND (%u/3)\n", op, a);
	}
	return E_TIMEDOUT;
}

/* complete events already queued during a download; 0 if one reports an error */
static int evt_drain(const char *what)
{
	int ok = 1;
	unsigned pos = 0;
	bt_poll();
	while (pos < b.rxn) {
		if (b.rxq[pos] != 0x04) {
			pos++;
			continue;
		}
		if (pos + 3 > b.rxn)
			break;
		unsigned el = b.rxq[pos + 2];
		if (pos + 3 + el > b.rxn)
			break;
		uint8_t ev = b.rxq[pos + 1];
		const uint8_t *d = &b.rxq[pos + 3];
		if (ev == 0x0e && el >= 4) {
			if (d[3]) {
				kprintf("BT FW %s: COMMAND COMPLETE %04x STATUS %x\n", what, le16(d + 1), d[3]);
				ok = 0;
			} else
				b.ev_cc++;
		} else if (ev == 0xff && el >= 3 && d[0] == 0 && d[1] == EDL_TLV_DNLD_RES_EVT && d[2]) {
			kprintf("BT FW %s: TLV VENDOR EVENT STATUS %x\n", what, d[2]);
			ok = 0;
		} else if (++b.ev_other <= 6)
			hex("EVENT DURING DOWNLOAD", &b.rxq[pos], 3 + el);
		pos += 3 + el;
	}
	rxq_drop(pos);
	return ok;
}

/* ---------------------------------------------------------------- QCA setup */

static int qca_version(struct bt_info *bi, uint16_t *patch_ver)
{
	static const uint8_t req[1] = { EDL_VER_REQ };
	uint8_t r[64];
	unsigned n = 0;
	int e = bt_hci_cmd(EDL_PATCH_CMD, req, 1, r, &n, 1000);
	if (e) {
		kprintf("BT QCA VERSION: NO EVENT (%d)\n", e);
		return 0;
	}
	if (r[0] != 0xff || n < 16 || r[2] != EDL_CMD_REQ_RES_EVT || r[3] != EDL_APP_VER_RES_EVT) {
		hex("QCA VERSION: NOT A VERSION REPLY", r, n);
		return 0;
	}
	bi->product_id = le32(r + 4);
	*patch_ver = le16(r + 8);
	bi->rom_ver = le16(r + 10);
	bi->soc_id = le32(r + 12);
	uint32_t soc_ver = (bi->soc_id << 16) | bi->rom_ver;
	bi->rom = ((soc_ver & 0xf00u) >> 4) | (soc_ver & 0xfu);
	kprintf("BT QCA: PRODUCT %x PATCH %x ROM %x SOC %x -> FILES CRBTFW%02x.TLV / CRNV%02x.BIN\n", bi->product_id,
		*patch_ver, bi->rom_ver, bi->soc_id, bi->rom, bi->rom);
	return 1;
}

static int baud_code(unsigned baud)
{
	switch (baud) {
	case 115200: return 0;
	case 230400: return 5;
	case 460800: return 7;
	case 921600: return 10;
	case 1000000: return 11;
	case 2000000: return 13;
	case 3000000: return 14;
	case 3200000: return 17;
	default: return -1;
	}
}

static int local_version(struct bt_info *bi, const char *when)
{
	uint8_t r[64];
	unsigned n = 0;
	int e = bt_hci_cmd(0x1001, 0, 0, r, &n, 1000);
	if (e || r[0] != 0x0e || n < 14 || r[5]) {
		kprintf("BT READ LOCAL VERSION (%s): FAILED (%d)\n", when, e);
		return 0;
	}
	bi->hci_ver = r[6], bi->hci_rev = le16(r + 7), bi->lmp_ver = r[9], bi->manufacturer = le16(r + 10),
	bi->lmp_sub = le16(r + 12);
	kprintf("BT LOCAL VERSION (%s): HCI %u REV %x, LMP %u SUB %x, MANUFACTURER %x\n", when, bi->hci_ver, bi->hci_rev,
		bi->lmp_ver, bi->lmp_sub, bi->manufacturer);
	return 1;
}

/* hci_qca qca_set_speed for WCN399x: command at the old speed, 10 ms, host switch, check with Read Local Version */
static int qca_set_baud(struct bt_info *bi, unsigned baud)
{
	unsigned div;
	int code = baud_code(baud);
	if (code < 0 || (!b.dfs && pick_row(baud, &div) < 0))
		return 0;
	flow(0);
	b.rxn = 0;
	uint8_t c = (uint8_t)code;
	if (!hci_send(EDL_SET_BAUD, &c, 1))
		return 0;
	delay_ms(10);
	if (!set_baud(baud))
		return 0;
	b.rxn = 0;
	rx_start();
	uint8_t r[64];
	unsigned n;
	if (!hci_wait(EDL_SET_BAUD, W_CC | W_VSE, r, &n, 100))
		hex("BAUD CHANGE EVENT", r, n);
	flow(1);
	return local_version(bi, "NEW BAUD");
}

/* NVM: HCI transport tag 17 (data[0] bit 7 = in-band sleep, data[2] = baud code on WCN3990), deep sleep tag 27 */
static int nvm_edit(uint8_t *fw, uint32_t size, int code, int ibs)
{
	uint32_t tl = le32(fw), limit = size < 4 + (tl >> 8) ? size : 4 + (tl >> 8);
	unsigned best_start = 4, best_n = 0, i17 = 0, i27 = 0;
	for (unsigned start = 4; start <= 8; start += 4) {	/* some images carry one more header word */
		unsigned idx = start, prev = 0, n = 0, a = 0, c = 0;
		while (idx + 12 <= limit) {
			unsigned id = le16(fw + idx), len = le16(fw + idx + 2);
			if (!id || id > 0x400 || id <= prev || idx + 12 + len > limit)
				break;
			if (id == TAG_HCI)
				a = idx;
			else if (id == TAG_DEEP_SLEEP)
				c = idx;
			n++, prev = id, idx += 12 + len;
		}
		if (n > best_n)
			best_n = n, best_start = start, i17 = a, i27 = c;
	}
	kprintf("BT NVM: %u BYTES, TYPE %u, %u TAGS FROM %u, HCI TAG AT %u, DEEP SLEEP TAG AT %u\n", size, tl & 0xff,
		best_n, best_start, i17, i27);
	if (best_n < 3)
		return 0;
	if (i17 && le16(fw + i17 + 2) >= 3) {
		uint8_t *t = fw + i17 + 12, o0 = t[0], o2 = t[2];
		t[0] = ibs ? (t[0] | 0x80) : (t[0] & 0x7f);
		t[2] = (uint8_t)code;			/* data[1] is another UART setting: keep it */
		kprintf("BT NVM HCI TAG: DATA0 %x -> %x, DATA1 %x KEPT, DATA2 (BAUD) %x -> %x\n", o0, t[0], t[1], o2, t[2]);
	}
	if (i27 && le16(fw + i27 + 2) >= 1) {
		uint8_t *t = fw + i27 + 12, o = t[0];
		t[0] = ibs ? (t[0] | 1) : (t[0] & ~1u);
		kprintf("BT NVM DEEP SLEEP: %x -> %x\n", o, t[0]);
	}
	return 1;
}

/* qca_download_firmware: the whole file in 243-byte segments {0x1e, len, data}. download_mode 3 (rampatch): only the
 * last (or a short) segment is acknowledged, by vendor event {0, 4, status}; mode 0 (NVM): every segment. */
static int send_tlv(const char *what, const uint8_t *fw, uint32_t size, unsigned mode)
{
	static uint8_t cmd[TLV_SEG + 2];
	uint8_t r[64];
	unsigned n, segs = (size + TLV_SEG - 1) / TLV_SEG, seg = 0, pct = 25;
	uint64_t t0 = ticks();
	b.rxn = 0, b.ev_cc = b.ev_other = 0, b.extra_us = 500000;
	kprintf("BT FW %s: %u BYTES, %u SEGMENTS, MODE %u\n", what, size, segs, mode);
	for (uint32_t off = 0; off < size; seg++) {
		unsigned len = size - off < TLV_SEG ? size - off : TLV_SEG;
		int last = off + len >= size || len < TLV_SEG;
		unsigned m = last ? 0 : mode;
		cmd[0] = EDL_TLV_REQ, cmd[1] = (uint8_t)len;
		for (unsigned i = 0; i < len; i++)
			cmd[2 + i] = fw[off + i];
		if (!hci_send(EDL_PATCH_CMD, cmd, len + 2)) {
			kprintf("BT FW %s: SEGMENT %u/%u: TX FAILED\n", what, seg + 1, segs);
			goto fail;
		}
		if (m == 0 || m == 2) {
			if (hci_wait(EDL_PATCH_CMD, W_VSE, r, &n, last ? 10000 : 2000)) {
				kprintf("BT FW %s: SEGMENT %u/%u: NO VENDOR EVENT\n", what, seg + 1, segs);
				goto fail;
			}
			if (n < 5 || r[2] != EDL_CMD_REQ_RES_EVT || r[3] != EDL_TLV_DNLD_RES_EVT || r[4]) {
				hex("SEGMENT EVENT: ERROR", r, n);
				goto fail;
			}
		}
		if (!evt_drain(what))
			goto fail;
		off += len;
		while (pct <= 100 && (seg + 1) * 100 >= segs * pct) {
			kprintf("BT FW %s: %u%% (%u/%u)\n", what, pct, seg + 1, segs);
			pct += 25;
		}
	}
	b.extra_us = 0;
	kprintf("BT FW %s: DONE IN %lu MS (%u CMD COMPLETE, %u OTHER EVENTS)\n", what, ms_since(t0), b.ev_cc, b.ev_other);
	return 1;
fail:
	b.extra_us = 0;
	kprintf("BT FW %s: FAILED AFTER %u/%u SEGMENTS\n", what, seg, segs);
	return 0;
}

int bt_open(struct bt_info *bi)
{
	memset(bi, 0, sizeof(*bi));
	memset(&b, 0, sizeof(b));
	b.bi = bi, b.rcg_row = ~0u, b.nowake = 1;
	bi->stage = 1;
	gcc_wr(GCC_VOTE, gcc_rd(GCC_VOTE) | VOTE_BITS);
	if (!branch_on(CBCR_M_AHB) || !branch_on(CBCR_S_AHB) || !branch_on(CBCR_S3)) {
		kprintf("BT CLOCKS: BRANCHES OFF (M_AHB %x S_AHB %x S3 %x)\n", gcc_rd(CBCR_M_AHB), gcc_rd(CBCR_S_AHB),
			gcc_rd(CBCR_S3));
		return -1;
	}
	bi->stage = 2;
	if (!gpll0_check(bi))
		return -2;
	b.dfs = bi->dfs = gcc_rd(RCG + 0x14) & 1u;
	kprintf("BT S3 RCG: CMD %x CFG %x DFS %x\n", gcc_rd(RCG), gcc_rd(RCG + 4), gcc_rd(RCG + 0x14));
	if (b.dfs)
		for (unsigned l = 0; l < 8; l++) {
			b.dfs_hz[l] = dfs_level_hz(l);
			kprintf("BT S3 DFS LEVEL %u: %lu HZ\n", l, (unsigned long)b.dfs_hz[l]);
		}
	bi->stage = 3;
	pins_uart();
	bi->se_fw = se_rd(SE_FW_REV);
	if (((bi->se_fw >> 8) & 0xff) != PROTO_UART) {
		kprintf("BT SE3: PROTOCOL %u, NOT UART (FW REV %x)\n", (bi->se_fw >> 8) & 0xff, bi->se_fw);
		return -3;
	}
	if (se_rd(SE_STATUS) & (ST_M_ACTIVE | ST_S_ACTIVE)) {
		kprintf("BT SE3: BUSY (STATUS %x)\n", se_rd(SE_STATUS));
		return -4;
	}
	bi->qup_ver = rd32(QUP0 + 4);
	b.os = bi->os = (bi->qup_ver && bi->qup_ver != 0xffffffffu && bi->qup_ver >= 0x20050000u) ? 16 : 32;
	bi->tx_depth = (se_rd(SE_HW_PARAM_0) >> 16) & 0x3f;
	bi->rx_depth = (se_rd(SE_HW_PARAM_1) >> 16) & 0x3f;
	kprintf("BT SE3: FW %x, QUP %x (OVERSAMPLING %u), FIFO TX %u RX %u WORDS\n", bi->se_fw, bi->qup_ver, b.os,
		bi->tx_depth, bi->rx_depth);
	if (bi->tx_depth < 8 || bi->rx_depth < 8)
		return -5;
	b.tx_chunk = 4 * (bi->tx_depth - 2);
	bi->stage = 4;
	/* geni_se_init + FIFO mode + UART framing 8N1, flow control off for now */
	se_wr(SE_CGC_CTRL, se_rd(SE_CGC_CTRL) | 0x7fu);
	se_wr(SE_DMA_GENERAL_CFG, se_rd(SE_DMA_GENERAL_CFG) | 0xfu);
	se_wr(SE_OUTPUT_CTRL, 0x7fu);
	se_wr(SE_FORCE_DEFAULT, 1u);
	se_wr(SE_GSI_EVENT_EN, 0);
	se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_S_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_DMA_TX_IRQ_CLR, 0xffffffffu);
	se_wr(SE_DMA_RX_IRQ_CLR, 0xffffffffu);
	se_wr(SE_IRQ_EN, (se_rd(SE_IRQ_EN) | (1u << 2) | (1u << 3)) & ~3u);
	se_wr(SE_DMA_MODE_EN, se_rd(SE_DMA_MODE_EN) & ~1u);
	packing();
	se_wr(SE_RX_WM, 2);
	se_wr(SE_RX_RFR_WM, bi->rx_depth - 2);
	se_wr(SE_RX_STALE, 160);
	se_wr(SE_TX_WORD_LEN, 8);
	se_wr(SE_RX_WORD_LEN, 8);
	se_wr(SE_TX_STOP_LEN, 0);
	se_wr(SE_TX_PARITY, 0);
	se_wr(SE_RX_PARITY, 0);
	se_wr(SE_RX_TRANS_CFG, 0);
	se_wr(SE_TX_TRANS_CFG, CTS_MASK);
	se_wr(SE_MANUAL_RFR, 0);
	static const unsigned plan[] = { 2400, 115200, 3000000 };
	for (unsigned i = 0; i < 3; i++) {
		unsigned div = 0;
		int ok = 0;
		if (b.dfs) {
			for (unsigned l = 0; l < 8 && !ok; l++)
				ok = b.dfs_hz[l] && b.dfs_hz[l] % ((uint64_t)plan[i] * b.os) == 0;
		} else
			ok = pick_row(plan[i], &div) >= 0;
		kprintf("BT BAUD PLAN %u: %s\n", plan[i], ok ? "EXACT" : "NO EXACT CLOCK");
		if (!ok)
			return -6;
	}
	bi->stage = 5;
	if (rails_on())
		return -7;
	bi->stage = 6;
	return 0;
}

int bt_power_on(struct bt_info *bi)
{
	if (!set_baud(2400))
		return -1;
	pulse(PULSE_OFF);
	if (!set_baud(115200))
		return -2;
	pulse(PULSE_ON);
	flow(1);
	rx_poll();
	kprintf("BT POWER-ON PULSE SENT: %u STRAY RX BYTES, IOS %x\n", b.rxn, se_rd(SE_GENI_IOS));
	b.rxn = 0;
	bi->stage = 7;
	return 0;
}

int bt_setup(struct bt_info *bi, const uint8_t *patch, uint32_t plen, const uint8_t *nvm, uint32_t nlen,
	     unsigned oper_baud, int ibs)
{
	uint8_t r[64];
	unsigned n = 0;
	int e = bt_hci_cmd(0x0c03, 0, 0, r, &n, 1000);		/* HCI Reset at 115200 */
	if (e)
		kprintf("BT HCI RESET (ROM): NO EVENT (%d)\n", e);
	else
		hex("HCI RESET (ROM)", r, n);
	local_version(bi, "ROM");
	if (!qca_version(bi, &bi->patch_ver_before))
		return -1;
	bi->stage = 8;
	if (nlen > sizeof(nvm_copy) || plen < 28 || (le32(patch) & 0xff) != 1) {
		kprintf("BT FW: BAD FILES (PATCH %u BYTES TYPE %u, NVM %u BYTES)\n", plen, plen ? le32(patch) & 0xff : 0, nlen);
		return -2;
	}
	unsigned mode = patch[14] <= 3 ? patch[14] : 0;
	kprintf("BT PATCH FILE: %u BYTES, MODE %u, PRODUCT %x, ROM BUILD %x, PATCH VERSION %x\n", plen, patch[14],
		le16(patch + 16), le16(patch + 18), le16(patch + 20));
	memcpy(nvm_copy, nvm, nlen);
	if (!nvm_edit(nvm_copy, nlen, baud_code(oper_baud), ibs))
		return -3;
	if (!qca_set_baud(bi, oper_baud))
		return -4;
	bi->stage = 9;
	if (!send_tlv("PATCH", patch, plen, mode))
		return -5;
	delay_ms(10);
	if (!send_tlv("NVM", nvm_copy, nlen, 0))
		return -6;
	bi->stage = 10;
	delay_ms(10);
	for (unsigned i = 0; i < 20; i++) {	/* a WAKE_IND may come first: acknowledge it */
		bt_poll();
		delay_ms(10);
	}
	e = bt_hci_cmd(0x0c03, 0, 0, r, &n, 10000);	/* qca_send_reset: 10 s like Linux */
	if (e) {
		kprintf("BT HCI RESET AFTER DOWNLOAD: NO EVENT (%d), IOS %x\n", e, se_rd(SE_GENI_IOS));
		return -7;
	}
	hex("HCI RESET (PATCHED)", r, n);
	b.nowake = !ibs;				/* setup's IBS-disabled phase ends with the reset */
	bi->stage = 11;
	qca_version(bi, &bi->patch_ver_after);
	if (!local_version(bi, "PATCHED"))
		return -8;
	e = bt_hci_cmd(0x1009, 0, 0, r, &n, 1000);	/* Read_BD_ADDR */
	if (e || r[0] != 0x0e || n < 12 || r[5]) {
		kprintf("BT READ BD_ADDR FAILED (%d)\n", e);
		return -9;
	}
	for (unsigned i = 0; i < 6; i++)
		bi->bdaddr[i] = r[11 - i];
	bi->stage = 12;
	return 0;
}
