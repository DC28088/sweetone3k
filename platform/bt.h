#pragma once
#include <stdint.h>

/*
 * WCN3990 Bluetooth controller on QUP0 SE3 (GENI UART at 0x88c000), from bare metal: clocks, pins, UART, power
 * pulses, HCI, the QCA firmware download (rampatch + NVM) and in-band sleep. Facts from ios-sweet's working driver
 * (xnu patch 0154, itself from Bergamota's MIT code, and Linux's btqca.c / hci_qca.c / qcom_geni_serial.c);
 * re-implemented here. Needs smem_init() + rpmh_init() first (the rails are voted over RPMh, never off).
 */

struct bt_info {
	int stage;				/* how far bt_open / bt_setup got (for the log) */
	uint32_t se_fw, qup_ver, os, tx_depth, rx_depth, dfs;
	uint64_t gpll0_hz, gpll0_even_hz;
	/* after bt_setup */
	uint32_t product_id, soc_id, rom;
	uint16_t patch_ver_before, patch_ver_after, rom_ver;
	uint8_t hci_ver, lmp_ver;
	uint16_t hci_rev, manufacturer, lmp_sub;
	uint8_t bdaddr[6];			/* most significant byte first */
	unsigned baud;
};

struct bt_stats {
	unsigned tx_pkts, rx_bytes, rx_fifo_err, ibs_sleep, ibs_wake_rx, ibs_wake_tx, ibs_ack_tx, wake_fail,
		 timeouts, garbage, ev_dropped, acl_rx, acl_tx, acl_dropped;
};

int bt_open(struct bt_info *bi);		/* clocks, pins, UART open, rails; 0 = ok */
int bt_power_on(struct bt_info *bi);		/* 2400-baud off pulse, 115200-baud on pulse; 0 = ok */
/* QCA setup: version, baud change to oper_baud, rampatch, NVM (copied and edited), HCI Reset, version,
 * Read Local Version, BD address. ibs: Linux's NVM in-band sleep + deep sleep bits. 0 = ok. */
int bt_setup(struct bt_info *bi, const uint8_t *patch, uint32_t patch_len, const uint8_t *nvm, uint32_t nvm_len,
	     unsigned oper_baud, int ibs);
/* one HCI command; rsp = event code, length, parameters (at most 64 bytes). 0, or negative */
int bt_hci_cmd(uint16_t opcode, const uint8_t *params, unsigned plen, uint8_t *rsp, unsigned *rlen,
	       unsigned timeout_ms);
void bt_poll(void);				/* drain RX, answer the controller's in-band sleep bytes */
int bt_event(uint8_t *out, unsigned max);	/* next queued event: code, length, params; its size or 0 */
int bt_acl_recv(uint8_t *out);			/* next ACL packet: handle+flags le16, length le16, data; size or 0 */
int bt_acl_send(uint16_t handle, int first, const uint8_t *d, unsigned len);	/* waits for a controller buffer */
int bt_acl_config(unsigned *mtu, unsigned *credits);	/* Read_Buffer_Size: ACL payload size and buffer count */
const struct bt_stats *bt_stats(void);

/* 1: bt.c and bthost.c print nothing (they run on a core that must not use the console) */
extern volatile int bt_quiet;
#define BT_LOG(...) do { if (!bt_quiet) kprintf(__VA_ARGS__); } while (0)
