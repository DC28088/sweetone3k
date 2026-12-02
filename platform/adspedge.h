#pragma once
#include <stdint.h>
#include <stddef.h>

typedef void (*edge_rx_fn)(const uint8_t *pkt, size_t n);

int edge_open(unsigned settle_ms, uint64_t t0_ticks);	/* map items, settle, resync, send VERSION */
void edge_poll(unsigned ms);				/* handle everything that arrives, for ms */
void edge_set_rx(edge_rx_fn qrtr, edge_rx_fn apr);
int edge_ipcrtr_up(void);
int edge_apr_up(void);
int edge_ipcrtr_send(const void *pkt, size_t n);
int edge_apr_send(const void *pkt, size_t n);
/* fastrpcglink-apps-dsp (opened by the ADSP): FastRPC replies to rpc, our invokes out */
void edge_set_rpc_rx(edge_rx_fn rpc);
int edge_rpc_up(void);
int edge_rpc_send(const void *pkt, size_t n);
uint64_t edge_ms(void);					/* ms since t0_ticks */
void edge_summary(void);
