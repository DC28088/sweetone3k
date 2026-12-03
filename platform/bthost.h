#pragma once
#include <stdint.h>

/*
 * A small Bluetooth Classic host on top of bt.c: discoverable + connectable as an audio sink (class of device
 * loudspeaker), Secure Simple Pairing "Just Works" (we have no keyboard; the source shows a consent prompt), link
 * keys kept in RAM (bthost_add_key restores one), L2CAP basic mode, an SDP server with one A2DP Sink record, and
 * AVDTP signaling for one SBC stream end point (44.1/48 kHz, any channel mode, bitpool 2-53). The media packets'
 * SBC frames go to the callback. Single core, polled: call bthost_poll() often.
 */

struct bthost_sbc_cfg {
	unsigned rate, channels, blocks, subbands, mode, alloc, min_bitpool, max_bitpool;
};

struct bthost_stats {
	unsigned connections, disconnections, pairings, pair_fail, keys_given, keys_missing, l2cap_open, sdp_requests,
		 avdtp_cmds, avdtp_rejects, starts, suspends, media_pkts, media_frames, media_bytes, media_lost,
		 media_bad, last_seq, ctl_opens, ctl_refused, ctl_rx, ctl_tx;
};

typedef void (*bthost_media_fn)(const uint8_t *sbc, unsigned len, unsigned frames, uint32_t rtp_ts);
/* the SWEETONE3K control channel: L2CAP PSM 0x1001, basic mode, accepted on encrypted (paired) links only; one
 * message per SDU (see docs/03-bt-control.md) */
#define BTHOST_PSM_CTL	0x1001u
typedef void (*bthost_ctl_fn)(const uint8_t *msg, unsigned len);

int bthost_init(const char *name);		/* after bt_setup: name, class, SSP, event mask, EIR, scan on */
void bthost_poll(void);
void bthost_shutdown(void);			/* disconnect all, scan off */
void bthost_on_media(bthost_media_fn fn);
void bthost_on_ctl(bthost_ctl_fn fn);
int bthost_ctl_open(void);			/* a control channel is configured both ways */
int bthost_ctl_send(const uint8_t *msg, unsigned len);	/* 0 = sent; len <= bthost_ctl_mtu() */
unsigned bthost_ctl_mtu(void);
int bthost_streaming(void);			/* 1 while the source has the stream started */
int bthost_connected(void);
const struct bthost_sbc_cfg *bthost_config(void);	/* the configuration the source chose */
const struct bthost_stats *bthost_stats(void);
/* link keys: restore one (e.g. saved on the PC from an earlier session), or fetch the newest (for saving) */
void bthost_add_key(const uint8_t addr[6], const uint8_t key[16], uint8_t type);
int bthost_last_key(uint8_t addr[6], uint8_t key[16], uint8_t *type);
