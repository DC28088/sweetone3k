#pragma once
#include <stdint.h>

/*
 * Bare-metal access to the sweet (SM7150) LPASS digital codec: LPI TLMM pins, the Bolero TX/RX macros and their
 * SoundWire masters, which reach the WCD9375 (wcd937x). Register layouts and sequences follow the vendor
 * audio-kernel (MiCode vendor_qcom_opensource_audio-kernel, branch sweet-r-oss): soc/pinctrl-lpi.c,
 * asoc/codecs/bolero/{bolero-cdc,tx-macro,rx-macro}.c, soc/swr-mstr-ctrl.c, asoc/codecs/wcd937x/.
 * Every register here is only reachable after the ADSP granted the LPASS core vote and the TX macro clocks
 * (AFE commands, see apps/audiodiag): touching them earlier may stall the bus.
 */

#define LPI_TLMM	0x62b40000UL	/* 32 pins, 0x1000 apart */
#define CDC_TX_BASE	0x62ec0000UL	/* Bolero TX macro */
#define CDC_RX_BASE	0x62ee0000UL	/* Bolero RX macro (register offsets as bolero-cdc-registers.h minus 0x1000) */
#define SWRM_TX_BASE	0x62ed0000UL	/* SoundWire master 3 (TX): WCD937x TX slave 0x01170223, register access */
#define SWRM_RX_BASE	0x62ef0000UL	/* SoundWire master 2 (RX): WCD937x RX slave 0x01170224, HPH/EAR/AUX data */

#define WCD937X_RESET_PIN	24	/* LPI gpio24, func2 (sm6150-lpi.dtsi) */
#define WCD937X_TX_SLAVE_ID	0x01170223u
#define WCD937X_RX_SLAVE_ID	0x01170224u

enum lpi_pull { LPI_NO_PULL = 0, LPI_PULL_DOWN = 1, LPI_KEEPER = 2, LPI_PULL_UP = 3 };

uint32_t lpi_val(unsigned pin);
uint32_t lpi_dir(unsigned pin);
/* Function, drive (2..16 mA), pull; out < 0: input, else output driving out (lpi_config_set + lpi_gpio_set_mux). */
void lpi_pin(unsigned pin, unsigned func, unsigned drive_ma, enum lpi_pull pull, int out);

/* Bolero: macro MCLK (tx_macro_mclk_enable: FREQ_MCLK, MCLK_CONTROL, FS_CNT) and SoundWire clock enable. */
void cdc_tx_mclk_on(void);
void cdc_rx_mclk_on(void);
void cdc_swr_clk_on(uintptr_t swr_control);	/* reset pulse + enable, as tx/rx_swrm_clock with reset_swr */
#define CDC_TX_SWR_CONTROL	(CDC_TX_BASE + 0x008)
#define CDC_RX_SWR_CONTROL	(CDC_RX_BASE + 0x108)

/* SoundWire master (swr-mstr-ctrl.c). */
struct swrm_slave {
	unsigned dev_num;		/* logical device number (1..) assigned by auto-enumeration */
	uint32_t id_lo, id_hi;		/* SWRM_ENUMERATOR_SLAVE_DEV_ID_1/2 */
	unsigned status;		/* SWRM_MCP_SLV_STATUS field: 1 attached OK, 2 alert */
};
uint32_t swrm_rd(uintptr_t base, unsigned reg);
void swrm_master_init(uintptr_t base);			/* swrm_master_init(): 9.6 MHz bus, 50 rows x 2 cols */
int swrm_find_slave(uintptr_t base, uint32_t id_lo, struct swrm_slave *s);	/* 0 = attached */
int swrm_read(uintptr_t base, unsigned dev, unsigned reg, uint8_t *val);	/* command FIFO read */
void swrm_write(uintptr_t base, unsigned dev, unsigned reg, uint8_t val);	/* command FIFO write */
void swrm_write_id(uintptr_t base, unsigned dev, unsigned id, unsigned reg, uint8_t val);	/* explicit cmd id */
/* swrm_slvdev_datapath_control(enable) for the RX master's HPH port only (master port 1 <-> slave DP1,
 * HPH_L|HPH_R, rx_frame_params[0]); returns the bank switched to. */
int swrm_rx_hph_port_enable(uintptr_t base, unsigned dev);
void udelay(unsigned us);

#define SWRM_COMP_HW_VERSION	0x000
#define SWRM_COMP_PARAMS	0x100
#define SWRM_INTERRUPT_STATUS	0x200
#define SWRM_CMD_FIFO_STATUS	0x30c
#define SWRM_MCP_SLV_STATUS	0x1090
