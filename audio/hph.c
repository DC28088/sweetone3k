/*
 * Headphone path (see hph.h). Register names are those of the vendor headers; the values and their order
 * are copied from the vendor events, with the source function named at each block.
 */
#include "hph.h"
#include "lpass_cdc.h"
#include "../platform/sys.h"
#include "../platform/fb.h"

/* ---- WCD937x (wcd937x-registers.h, base 0x3000), through the TX SoundWire slave ---- */
#define WCD_ANA_BIAS			0x3001
#define WCD_ANA_RX_SUPPLIES		0x3008
#define WCD_ANA_HPH			0x3009
#define WCD_BIAS_VBG_FINE_ADJ		0x3029
#define WCD_CLASSH_MODE_2		0x3098
#define WCD_CLASSH_MODE_3		0x3099
#define WCD_FLYBACK_VNEG_CTRL_1		0x30a5
#define WCD_FLYBACK_VNEG_CTRL_4		0x30a8
#define WCD_FLYBACK_VNEGDAC_CTRL_2	0x30af
#define WCD_RX_OCP_CTL			0x30b6
#define WCD_RX_BIAS_FLYB_BUFF		0x30c7
#define WCD_HPH_OCP_CTL			0x30ce
#define WCD_HPH_L_EN			0x30d3
#define WCD_HPH_L_TEST			0x30d4
#define WCD_HPH_R_EN			0x30d6
#define WCD_HPH_R_TEST			0x30d7
#define WCD_HPH_RDAC_CLK_CTL1		0x30d9
#define WCD_HPH_SURGE_HPHLR_SURGE_EN	0x30e2
#define WCD_SLEEP_CTL			0x3103
#define WCD_LDORXTX_CONFIG		0x312a
#define WCD_HPH_NEW_INT_HPH_TIMER1	0x313a
#define WCD_MICB1_TEST_CTL_1		0x306b
#define WCD_DIGITAL_CDC_ANA_CLK_CTL	0x3408
#define WCD_DIGITAL_CDC_DIG_CLK_CTL	0x3409
#define WCD_DIGITAL_CDC_RX0_CTL		0x340d
#define WCD_DIGITAL_CDC_RX1_CTL		0x340e
#define WCD_DIGITAL_CDC_RX2_CTL		0x340f
#define WCD_DIGITAL_CDC_COMP_CTL_0	0x3414
#define WCD_DIGITAL_CDC_HPH_GAIN_CTL	0x344e
#define WCD_DIGITAL_INTR_STATUS_0	0x346e

/* ---- Bolero RX macro (bolero-cdc-registers.h minus RX_START_OFFSET 0x1000) ---- */
#define RX_TOP_HPHL_COMP_LUT		0x028
#define RX_TOP_HPHR_COMP_LUT		0x03c
#define RX_INP_MUX_RX_INT0_CFG0		0x180
#define RX_INP_MUX_RX_INT1_CFG0		0x188
#define RX_CLSH_CRC			0x200
#define RX_CLSH_DECAY_CTRL		0x208
#define RX_CLSH_HPH_V_PA		0x20c
#define RX_CLSH_K1_MSB			0x21c
#define RX_CLSH_K1_LSB			0x220
#define RXn(n, o)			(0x400 + 0x80 * (n) + (o))	/* RX0/RX1/RX2 path block */
#define PATH_CTL			0x00
#define PATH_CFG0			0x04
#define PATH_CFG1			0x08
#define PATH_CFG2			0x0c
#define PATH_CFG3			0x10
#define VOL_CTL				0x14
#define PATH_MIX_CTL			0x18
#define PATH_SEC7			0x34
#define PATH_DSM_CTL			0x40

static struct hph_cfg cfg;

uint8_t wcd_rd(unsigned reg)
{
	uint8_t v = 0xee;
	if (swrm_read(SWRM_TX_BASE, cfg.tx_dev, reg, &v))
		kprintf("WCD READ %x FAILED\n", reg);
	return v;
}

static void wcd_wr(unsigned reg, uint8_t v) { swrm_write(SWRM_TX_BASE, cfg.tx_dev, reg, v); }

static void wcd_upd(unsigned reg, uint8_t mask, uint8_t val)
{
	uint8_t v = wcd_rd(reg);
	wcd_wr(reg, (uint8_t)((v & ~mask) | (val & mask)));
}

static uint32_t rx_rd(unsigned off) { return rd32(CDC_RX_BASE + off); }

static void rx_upd(unsigned off, uint32_t mask, uint32_t val)
{
	wr32(CDC_RX_BASE + off, (rd32(CDC_RX_BASE + off) & ~mask) | (val & mask));
	dsb();
}

int hph_codec_init(const struct hph_cfg *c)
{
	cfg = *c;
	/* wcd937x_init_reg */
	wcd_upd(WCD_SLEEP_CTL, 0x0e, 0x0e);
	wcd_upd(WCD_SLEEP_CTL, 0x80, 0x80);
	udelay(1000);
	wcd_upd(WCD_SLEEP_CTL, 0x40, 0x40);
	udelay(1000);
	wcd_upd(WCD_LDORXTX_CONFIG, 0x10, 0x00);
	wcd_upd(WCD_BIAS_VBG_FINE_ADJ, 0xf0, 0x80);
	wcd_upd(WCD_ANA_BIAS, 0x80, 0x80);
	wcd_upd(WCD_ANA_BIAS, 0x40, 0x40);
	udelay(10000);
	wcd_upd(WCD_ANA_BIAS, 0x40, 0x00);
	wcd_upd(WCD_HPH_OCP_CTL, 0xff, 0x3a);
	wcd_upd(WCD_RX_OCP_CTL, 0x0f, 0x02);
	wcd_upd(WCD_HPH_SURGE_HPHLR_SURGE_EN, 0xff, 0xd9);
	/* (the MICBx_TEST_CTL writes of wcd937x_init_reg are microphone-only and skipped) */
	/* "HPHL/HPHR Volume" (inverted 0..24 control -> field 24 - v; reset value 0 = control 24): the vendor default 20
	 * unless the caller asks for another (passthru: 24, the top; ~+6 dB if the steps are 1.5 dB as on other WCDs) */
	unsigned vol = c->analog_vol >= 1 && c->analog_vol <= 24 ? (unsigned)c->analog_vol : 20;
	wcd_upd(WCD_HPH_L_EN, 0x1f, (uint8_t)(24 - vol));
	wcd_upd(WCD_HPH_R_EN, 0x1f, (uint8_t)(24 - vol));

	/* rx_macro_init */
	for (unsigned n = 0; n < 3; n++) {
		rx_upd(RXn(n, PATH_SEC7), 0x07, 0x02);
		rx_upd(RXn(n, PATH_CFG3), 0x03, 0x02);
	}

	/* mixer path "headphones" (compander off) + hw_params 48 kHz */
	rx_upd(RX_INP_MUX_RX_INT0_CFG0, 0x0f, 5);	/* RX INT0_1 MIX1 INP0 = RX0 (INTn_1_INP_SEL_RX0) */
	rx_upd(RX_INP_MUX_RX_INT1_CFG0, 0x0f, 6);	/* RX INT1_1 MIX1 INP0 = RX1 */
	for (unsigned n = 0; n < 2; n++) {
		rx_upd(RXn(n, PATH_CFG0), 0x08, 0x08);	/* rx_macro_int_dem_inp_mux_put: look-ahead delay */
		rx_upd(RXn(n, PATH_CFG1), 0x01, 0x01);	/* RX INTn DEM MUX = CLSH_DSM_OUT */
		rx_upd(RXn(n, PATH_CTL), 0x0f, 0x04);	/* rx_macro_set_prim_interpolator_rate: 48 kHz */
		int db = cfg.digital_db < -84 ? -84 : cfg.digital_db > 0 ? 0 : cfg.digital_db;
		wr32(CDC_RX_BASE + RXn(n, VOL_CTL), (uint32_t)(uint8_t)(int8_t)db);	/* RX_RXn Digital Volume */
	}
	return 0;
}

/* rx_macro_enable_interp_clk (ON) for INT0/INT1 with compander, hd2 and idle detect off */
static void rx_interp_on(unsigned n)
{
	rx_upd(RXn(n, PATH_CTL), 0x10, 0x10);		/* main path PGA mute */
	rx_upd(RXn(n, PATH_DSM_CTL), 0x01, 0x01);
	rx_upd(RXn(n, PATH_CFG2), 0x03, 0x03);
	rx_upd(n ? RX_TOP_HPHR_COMP_LUT : RX_TOP_HPHL_COMP_LUT, 0x80, 0x80);	/* rx_macro_hphdelay_lutbypass */
	/* rx_macro_config_classh */
	rx_upd(RX_CLSH_CRC, 0x01, 0x01);
	rx_upd(RX_CLSH_K1_LSB, 0xff, 0xc0);
	rx_upd(RX_CLSH_K1_MSB, 0x0f, 0x00);
	rx_upd(RX_CLSH_HPH_V_PA, 0x3f, 0x1c);
	rx_upd(RX_CLSH_DECAY_CTRL, 0x07, 0x00);
	rx_upd(RXn(n, PATH_CFG0), 0x40, 0x40);
}

/* wcd937x_rx_clk_enable + wcd937x_codec_hph{l,r}_dac_event PRE_PMU */
static void wcd_dac_pre(unsigned r)
{
	if (!r) {
		wcd_upd(WCD_DIGITAL_CDC_DIG_CLK_CTL, 0x08, 0x08);
		wcd_upd(WCD_DIGITAL_CDC_ANA_CLK_CTL, 0x01, 0x01);
		wcd_upd(WCD_ANA_RX_SUPPLIES, 0x01, 0x01);
		wcd_upd(WCD_DIGITAL_CDC_RX0_CTL, 0x40, 0x00);
		wcd_upd(WCD_DIGITAL_CDC_RX1_CTL, 0x40, 0x00);
		wcd_upd(WCD_DIGITAL_CDC_RX2_CTL, 0x40, 0x00);
		wcd_upd(WCD_DIGITAL_CDC_ANA_CLK_CTL, 0x02, 0x02);
	}
	wcd_upd(WCD_DIGITAL_CDC_DIG_CLK_CTL, r ? 0x02 : 0x01, r ? 0x02 : 0x01);
	wcd_upd(WCD_DIGITAL_CDC_HPH_GAIN_CTL, r ? 0x08 : 0x04, r ? 0x08 : 0x04);
	wcd_upd(WCD_HPH_RDAC_CLK_CTL1, 0x80, 0x00);
}

/* DAC POST_PMU, compander off, class AB (no HD2 change) */
static void wcd_dac_post(unsigned r)
{
	wcd_upd(WCD_DIGITAL_CDC_COMP_CTL_0, r ? 0x01 : 0x02, 0x00);
	wcd_upd(r ? WCD_HPH_R_EN : WCD_HPH_L_EN, 0x20, 0x20);
	wcd_upd(WCD_HPH_NEW_INT_HPH_TIMER1, 0x02, 0x00);
}

/* wcd_cls_h_fsm(PRE_DAC, HPHL, CLS_AB) -> wcd_clsh_state_hph_l enable */
static void clsh_hph_ab_on(void)
{
	wcd_upd(WCD_ANA_RX_SUPPLIES, 0x02, 0x00);		/* set_buck_regulator_mode */
	wcd_upd(WCD_ANA_RX_SUPPLIES, 0x04, 0x00);		/* set_flyback_mode: default */
	wcd_upd(WCD_FLYBACK_VNEG_CTRL_4, 0xf0, 0x70);
	wcd_upd(WCD_FLYBACK_VNEGDAC_CTRL_2, 0xe0, 0xa0);	/* force_iq_ctl */
	udelay(100);
	wcd_upd(WCD_CLASSH_MODE_3, 0x02, 0x02);
	wcd_upd(WCD_CLASSH_MODE_2, 0xff, 0x1c);
	wcd_upd(WCD_FLYBACK_VNEG_CTRL_1, 0xe0, 0xe0);		/* flyback_ctrl on */
	wcd_upd(WCD_ANA_RX_SUPPLIES, 0x40, 0x40);
	udelay(100);
	wcd_upd(WCD_FLYBACK_VNEGDAC_CTRL_2, 0xe0, 0xe0);
	udelay(500);
	wcd_upd(WCD_RX_BIAS_FLYB_BUFF, 0x0f, 0x0a);		/* set_flyback_current */
	wcd_upd(WCD_RX_BIAS_FLYB_BUFF, 0xf0, 0xa0);
	udelay(100);
	wcd_upd(WCD_ANA_RX_SUPPLIES, 0x08, 0x00);		/* set_buck_mode: default */
	wcd_upd(WCD_ANA_RX_SUPPLIES, 0x80, 0x80);		/* buck_ctrl on */
	udelay(500);
	wcd_upd(WCD_CLASSH_MODE_2, 0xff, 0x3a);
	udelay(500);
	wcd_upd(WCD_ANA_HPH, 0x0c, 0x0c);			/* set_hph_mode(CLS_AB) */
}

int hph_power_up(void)
{
	/* seq 10, muxes: RX INT0_1 INTERP / RX INT1_1 INTERP PRE_PMU (rx_macro_enable_main_path) */
	rx_interp_on(0);
	rx_interp_on(1);
	/* POST_PMU: gain registers rewritten (they already hold the value) */

	/* seq 11, DACs RDAC1/RDAC2 */
	wcd_dac_pre(0);
	wcd_dac_pre(1);
	wcd_dac_post(0);
	wcd_dac_post(1);

	/* seq 12, mixers RX1/RX2: connect HPH_L/HPH_R (software state in the driver; applied below) */

	/* seq 13, PGAs HPHL/HPHR PRE_PMU */
	int bank = swrm_rx_hph_port_enable(SWRM_RX_BASE, cfg.rx_dev);	/* swr_slvdev_datapath_control(true) */
	clsh_hph_ab_on();
	wcd_upd(WCD_ANA_HPH, 0x20, 0x20);
	udelay(100);
	wcd_upd(WCD_ANA_HPH, 0x10, 0x10);	/* HPHR PRE_PMU; class-H state HPHL|HPHR adds nothing */
	udelay(100);
	wcd_upd(WCD_ANA_HPH, 0xc0, 0xc0);	/* the PGA power bits (ANA_HPH 7 and 6) */
	/* POST_PMU: compander off -> 20 ms */
	udelay(20000);
	wcd_upd(WCD_HPH_NEW_INT_HPH_TIMER1, 0x02, 0x02);
	wcd_upd(WCD_HPH_L_TEST, 0x01, 0x01);
	wcd_upd(WCD_ANA_RX_SUPPLIES, 0x02, 0x02);		/* CLS_AB */
	wcd_upd(WCD_HPH_R_TEST, 0x01, 0x01);
	for (unsigned n = 0; n < 2; n++) {			/* BOLERO_MACRO_EVT_RX_MUTE, unmute */
		rx_upd(RXn(n, PATH_CTL), 0x10, 0x00);
		rx_upd(RXn(n, PATH_MIX_CTL), 0x10, 0x00);
	}
	/* rx_macro_digital_mute(0): DSM on and a main input selected -> path clock enable */
	for (unsigned n = 0; n < 2; n++)
		if (rx_rd(RXn(n, PATH_DSM_CTL)) & 1)
			rx_upd(RXn(n, PATH_CTL), 0x20, 0x20);
	kprintf("HPH UP: SWR BANK %d\n", bank);
	return 0;
}

void hph_power_down(void)
{
	/* PGA PRE_PMD: test bits off, mute; then PA off, POST_PMD 20 ms, class-H off (reverse of on) */
	wcd_upd(WCD_HPH_L_TEST, 0x01, 0x00);
	wcd_upd(WCD_HPH_R_TEST, 0x01, 0x00);
	for (unsigned n = 0; n < 2; n++)
		rx_upd(RXn(n, PATH_CTL), 0x10, 0x10);
	wcd_upd(WCD_ANA_HPH, 0xc0, 0x00);
	udelay(20000);
	wcd_upd(WCD_ANA_HPH, 0x30, 0x00);
	wcd_upd(WCD_ANA_HPH, 0x0c, 0x00);			/* set_hph_mode(CLS_H_NORMAL) */
	wcd_upd(WCD_ANA_RX_SUPPLIES, 0x40, 0x00);		/* flyback off */
	udelay(600);
	wcd_upd(WCD_ANA_RX_SUPPLIES, 0x80, 0x00);		/* buck off */
	udelay(1000);
	wcd_upd(WCD_ANA_RX_SUPPLIES, 0x03, 0x00);
	for (unsigned n = 0; n < 2; n++) {			/* rx_macro_enable_interp_clk OFF */
		rx_upd(RXn(n, PATH_DSM_CTL), 0x01, 0x00);
		rx_upd(RXn(n, PATH_CTL), 0x20, 0x00);
		rx_upd(RXn(n, PATH_CTL), 0x40, 0x40);
		rx_upd(RXn(n, PATH_CTL), 0x40, 0x00);
	}
}

void hph_status(void)
{
	kprintf("WCD: RX_SUPPLIES %x HPH %x L_EN %x R_EN %x L_TEST %x R_TEST %x DIG_CLK %x ANA_CLK %x INTR0 %x\n",
		wcd_rd(WCD_ANA_RX_SUPPLIES), wcd_rd(WCD_ANA_HPH), wcd_rd(WCD_HPH_L_EN), wcd_rd(WCD_HPH_R_EN),
		wcd_rd(WCD_HPH_L_TEST), wcd_rd(WCD_HPH_R_TEST), wcd_rd(WCD_DIGITAL_CDC_DIG_CLK_CTL),
		wcd_rd(WCD_DIGITAL_CDC_ANA_CLK_CTL), wcd_rd(WCD_DIGITAL_INTR_STATUS_0));
	kprintf("RX MACRO: RX0 CTL %x CFG0 %x VOL %x DSM %x, RX1 CTL %x CFG0 %x VOL %x, INT0 MUX %x INT1 MUX %x CLSH %x\n",
		rx_rd(RXn(0, PATH_CTL)), rx_rd(RXn(0, PATH_CFG0)), rx_rd(RXn(0, VOL_CTL)), rx_rd(RXn(0, PATH_DSM_CTL)),
		rx_rd(RXn(1, PATH_CTL)), rx_rd(RXn(1, PATH_CFG0)), rx_rd(RXn(1, VOL_CTL)),
		rx_rd(RX_INP_MUX_RX_INT0_CFG0), rx_rd(RX_INP_MUX_RX_INT1_CFG0), rx_rd(RX_CLSH_CRC));
}
