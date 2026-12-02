#pragma once
#include <stdint.h>

/*
 * Headphone output path of the sweet codec: Bolero RX macro INT0/INT1 (AIF1 from CDC_DMA_RX_0, RX0 -> HPHL,
 * RX1 -> HPHR) -> RX SoundWire port 1 -> WCD9375 RDAC1/2 -> HPHL/HPHR PA. The vendor mixer path "headphones"
 * (mixer_paths_wcd9375.xml), powered in the order ASoC DAPM uses for it (muxes, DACs, mixers, PGAs), with the
 * register writes of the vendor audio-kernel events (rx-macro.c, wcd937x.c, wcd-clsh.c, swr-mstr-ctrl.c).
 * Differences from stock, chosen for a first bring-up: class AB instead of class-H ULP (no CLSH SoundWire port),
 * compander off. WCD937x registers go through the TX SoundWire slave (as the driver's regmap).
 * Preconditions: stage 3a done (clocks, SoundWire masters, codec enumerated), the AFE port started, L15A
 * (WCD937x buck supply) on.
 */

struct hph_cfg {
	unsigned tx_dev, rx_dev;	/* SoundWire device numbers of the WCD937x TX and RX slaves */
	int digital_db;			/* RX0/RX1 digital volume, -84..+40 dB (vendor default 0) */
	int analog_vol;			/* "HPHL/HPHR Volume" 1..24 (vendor default 20); 0 = default */
};

int hph_codec_init(const struct hph_cfg *c);	/* wcd937x_init_reg + rx_macro_init (once) */
int hph_power_up(void);				/* returns 0, or the step that failed */
void hph_power_down(void);
void hph_status(void);				/* print the key codec registers */
uint8_t wcd_rd(unsigned reg);
