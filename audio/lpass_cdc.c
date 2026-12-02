/*
 * LPASS digital codec primitives for bare metal (see lpass_cdc.h for the sources). MMU off: Device accesses.
 */
#include "lpass_cdc.h"
#include "../platform/sys.h"

void udelay(unsigned us)
{
	uint64_t t0 = ticks(), n = tick_hz() / 1000000 * us + 1;
	while (ticks() - t0 < n)
		;
}

/* ---- LPI TLMM (pinctrl-lpi.c): VAL_CTL +0 (pull [1:0], function [5:2], drive [8:6], out value [9]),
 *      DIR_CTL +4 (output enable [1]) ---- */

uint32_t lpi_val(unsigned pin) { return rd32(LPI_TLMM + 0x1000UL * pin); }
uint32_t lpi_dir(unsigned pin) { return rd32(LPI_TLMM + 0x1000UL * pin + 4); }

void lpi_pin(unsigned pin, unsigned func, unsigned drive_ma, enum lpi_pull pull, int out)
{
	uintptr_t r = LPI_TLMM + 0x1000UL * pin;
	uint32_t v = rd32(r);
	v &= ~0x3cu;
	v |= (func & 0xf) << 2;				/* lpi_gpio_set_mux */
	wr32(r, v);
	v &= ~(0x3u | 0x1c0u | 0x200u);
	v |= (uint32_t)pull;
	v |= ((drive_ma / 2 - 1) & 7) << 6;		/* lpi_drive_to_regval */
	if (out >= 0)
		v |= (uint32_t)(out ? 1 : 0) << 9;
	wr32(r, v);
	wr32(r + 4, out >= 0 ? 2u : 0u);
	dsb();
}

/* ---- Bolero macros (byte registers, one per 32-bit word) ---- */

static void set_bits(uintptr_t a, uint32_t mask, uint32_t val)
{
	wr32(a, (rd32(a) & ~mask) | (val & mask));
	dsb();
}

void cdc_tx_mclk_on(void)
{
	set_bits(CDC_TX_BASE + 0x090, 1, 1);	/* TX_TOP_CSR_FREQ_MCLK: 9.6 MHz */
	set_bits(CDC_TX_BASE + 0x000, 1, 1);	/* TX_CLK_RST_CTRL_MCLK_CONTROL */
	set_bits(CDC_TX_BASE + 0x004, 1, 1);	/* TX_CLK_RST_CTRL_FS_CNT_CONTROL */
}

void cdc_rx_mclk_on(void)
{
	set_bits(CDC_RX_BASE + 0x100, 1, 1);	/* RX_CLK_RST_CTRL_MCLK_CONTROL */
	set_bits(CDC_RX_BASE + 0x100, 2, 2);
	set_bits(CDC_RX_BASE + 0x104, 1, 1);	/* RX_CLK_RST_CTRL_FS_CNT_CONTROL */
}

void cdc_swr_clk_on(uintptr_t swr_control)
{
	set_bits(swr_control, 2, 2);		/* SWR reset */
	set_bits(swr_control, 1, 1);		/* SWR clock enable */
	set_bits(swr_control, 2, 0);
}

/* ---- SoundWire master (swr-mstr-ctrl.c, swrm_registers.h) ---- */

#define SWRM_COMP_CFG			0x004
#define SWRM_INTERRUPT_MASK		0x204
#define SWRM_INTERRUPT_CLEAR		0x208
#define SWRM_CPU_INTERRUPT_EN		0x210
#define SWRM_CMD_FIFO_WR_CMD		0x300
#define SWRM_CMD_FIFO_RD_CMD		0x304
#define SWRM_CMD_FIFO_CMD		0x308
#define SWRM_CMD_FIFO_CFG		0x314
#define SWRM_CMD_FIFO_RD_FIFO		0x318
#define SWRM_ENUMERATOR_CFG		0x500
#define SWRM_ENUM_DEV_ID_1(m)		(0x530 + 8 * (m))
#define SWRM_ENUM_DEV_ID_2(m)		(0x534 + 8 * (m))
#define SWRM_MCP_FRAME_CTRL_BANK(m)	(0x101c + 0x40 * (m))
#define SWRM_MCP_BUS_CTRL		0x1044
#define SWRM_MCP_CFG			0x1048
#define SWRM_INTR_MASK_VAL		0x1fdfdu	/* SWRM_INTERRUPT_STATUS_MASK */
#define PACK(data, dev, id, reg)	((uint32_t)(reg) | (uint32_t)(id) << 16 | (uint32_t)(dev) << 20 | (uint32_t)(data) << 24)

static uint8_t rcmd_id, wcmd_id;

uint32_t swrm_rd(uintptr_t base, unsigned reg) { return rd32(base + reg); }
static void swrm_wr(uintptr_t base, unsigned reg, uint32_t v) { wr32(base + reg, v); dsb(); }

void swrm_master_init(uintptr_t base)
{
	/* ssp_period = bus_clk * 2 / (rows * cols * frame_sync) = 9.6 MHz * 2 / (50 * 2 * 4 kHz) = 48 */
	swrm_wr(base, SWRM_MCP_FRAME_CTRL_BANK(0), (1u << 3) | (0u << 0) | ((48u - 1) << 16));
	swrm_wr(base, SWRM_ENUMERATOR_CFG, 1);			/* auto enumeration */
	uint32_t v = swrm_rd(base, SWRM_MCP_CFG);
	swrm_wr(base, SWRM_MCP_CFG, (v & ~0x3e0000u) | (0x1fu << 17));	/* max commands with no pings */
	swrm_wr(base, SWRM_CMD_FIFO_CFG, 3);			/* 3 retries per command */
	swrm_wr(base, SWRM_MCP_BUS_CTRL, 2);
	swrm_wr(base, SWRM_COMP_CFG, 2);			/* IRQ as pulse */
	swrm_wr(base, SWRM_COMP_CFG, 3);			/* + enable */
	swrm_wr(base, SWRM_INTERRUPT_CLEAR, 0xffffffffu);
	swrm_wr(base, SWRM_INTERRUPT_MASK, SWRM_INTR_MASK_VAL);
	swrm_wr(base, SWRM_CPU_INTERRUPT_EN, SWRM_INTR_MASK_VAL);	/* the GIC line stays unconfigured: polled */
}

int swrm_find_slave(uintptr_t base, uint32_t id_lo, struct swrm_slave *s)
{
	uint32_t st = swrm_rd(base, SWRM_MCP_SLV_STATUS);
	for (unsigned i = 1; i <= 4; i++) {
		uint32_t lo = swrm_rd(base, SWRM_ENUM_DEV_ID_1(i)), hi = swrm_rd(base, SWRM_ENUM_DEV_ID_2(i));
		if (lo != id_lo)
			continue;
		s->dev_num = i;
		s->id_lo = lo;
		s->id_hi = hi;
		s->status = (st >> (2 * i)) & 3;
		return s->status == 1 || s->status == 2 ? 0 : 1;
	}
	return -1;
}

int swrm_read(uintptr_t base, unsigned dev, unsigned reg, uint8_t *val)
{
	rcmd_id = rcmd_id < 14 ? rcmd_id + 1 : 0;
	uint32_t cmd = PACK(1, dev, rcmd_id, reg);
	udelay(100);
	swrm_wr(base, SWRM_CMD_FIFO_RD_CMD, cmd);
	udelay(250);
	for (unsigned tries = 0; tries < 4; tries++) {
		uint32_t v = swrm_rd(base, SWRM_CMD_FIFO_RD_FIFO);
		if (((v >> 8) & 0xf) == rcmd_id) {
			*val = (uint8_t)v;
			return 0;
		}
		udelay(500);
		if (tries == 2) {			/* as swrm_cmd_fifo_rd_cmd: flush and resend once */
			swrm_wr(base, SWRM_CMD_FIFO_CMD, 1);
			swrm_wr(base, SWRM_CMD_FIFO_RD_CMD, cmd);
		}
	}
	return -1;
}

void swrm_write(uintptr_t base, unsigned dev, unsigned reg, uint8_t val)
{
	uint8_t id = 0xf;			/* broadcast command id for device 0xf */
	if (dev != 0xf) {
		wcmd_id = wcmd_id < 14 ? wcmd_id + 1 : 0;
		id = wcmd_id;
	}
	swrm_wr(base, SWRM_CMD_FIFO_WR_CMD, PACK(val, dev, id, reg));
	udelay(dev == 0xf ? 10000 : 250);	/* MSM variant: 10 ms for a broadcast */
}

void swrm_write_id(uintptr_t base, unsigned dev, unsigned id, unsigned reg, uint8_t val)
{
	swrm_wr(base, SWRM_CMD_FIFO_WR_CMD, PACK(val, dev, id, reg));
	udelay(100);				/* the write FIFO is 16 deep; Linux bulk-writes without delay */
}

/* ---- data port programming (swrm_apply_port_config / swrm_copy_data_port_config, rx_frame_params[0]) ---- */

#define SWRM_MCP_STATUS			0x104c
#define SWRM_DP_PORT_CTRL(n, b)		(0x1124 + 0x100 * ((n) - 1) + 0x40 * (b))
#define SWRM_DP_PORT_CTRL_2(n, b)	(0x1128 + 0x100 * ((n) - 1) + 0x40 * (b))
#define SWRM_DP_BLOCK_CTRL_1(n)		(0x112c + 0x100 * ((n) - 1))
#define SWRM_DP_PORT_HCTRL(n, b)	(0x1134 + 0x100 * ((n) - 1) + 0x40 * (b))
#define SWRS_DP(n, b)			(0x100 * (n) + 0x10 * (b))	/* slave port n (0-based as the driver) */

static void hph_port_config(uintptr_t base, unsigned dev, unsigned bank)
{
	const unsigned sp = 0, si = 3, off1 = 0, off2 = 0, wd = 1, lane = 1, ch = 0x3;
	/* slave (WCD937x RX) side, command id 0 as the driver */
	swrm_write_id(base, dev, 0, 0x120 + SWRS_DP(sp, bank), ch);	/* channel enable */
	swrm_write_id(base, dev, 0, 0x122 + SWRS_DP(sp, bank), si);	/* sample control 1 */
	swrm_write_id(base, dev, 0, 0x124 + SWRS_DP(sp, bank), off1);	/* offset control 1 */
	swrm_write_id(base, dev, 0, 0x125 + SWRS_DP(sp, bank), off2);	/* offset control 2 */
	swrm_write_id(base, dev, 0, 0x103 + 0x100 * sp, wd);		/* block control 1 (word length) */
	swrm_write_id(base, dev, 0, 0x128 + SWRS_DP(sp, bank), lane);	/* lane control */
	/* master port 1 */
	swrm_wr(base, SWRM_DP_PORT_CTRL(1, bank), ch << 24 | off2 << 16 | off1 << 8 | si);
	swrm_wr(base, SWRM_DP_PORT_CTRL_2(1, bank), lane);
	swrm_wr(base, SWRM_DP_BLOCK_CTRL_1(1), wd);
	swrm_wr(base, SWRM_DP_PORT_HCTRL(1, bank), 0xf << 4 | 0);	/* hstart/hstop unset: 0xf0 */
}

int swrm_rx_hph_port_enable(uintptr_t base, unsigned dev)
{
	unsigned bank = (swrm_rd(base, SWRM_MCP_STATUS) & 1) ? 0 : 1;	/* the inactive bank */
	swrm_wr(base, SWRM_CPU_INTERRUPT_EN, SWRM_INTR_MASK_VAL);
	swrm_write(base, 0xf, 0xe0 + 0x10 * bank, 1);	/* SCP_HOST_CLK_DIV2_CTL_BANK(bank) (driver: id from wcmd_id) */
	hph_port_config(base, dev, bank);
	/* 50 rows x 16 columns: ssp_period = 9.6 MHz * 2 / (50 * 16 * 4 kHz) = 6 */
	uint32_t v = swrm_rd(base, SWRM_MCP_FRAME_CTRL_BANK(bank));
	v &= ~(0xf8u | 0x7u | 0xff0000u);
	v |= (1u << 3) | 7u | ((6u - 1) << 16);
	swrm_wr(base, SWRM_MCP_FRAME_CTRL_BANK(bank), v);
	swrm_write(base, 0xf, 0x60 + 0x10 * bank, (1 << 3) | 7);	/* enable_bank_switch: broadcast frame shape */
	hph_port_config(base, dev, bank ^ 1);				/* mirror into the now inactive bank */
	return (int)bank;
}
