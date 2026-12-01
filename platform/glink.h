#pragma once
#include <stdint.h>
#include <stddef.h>

#define GLINK_CMD_VERSION		0
#define GLINK_CMD_VERSION_ACK		1
#define GLINK_CMD_OPEN			2
#define GLINK_CMD_CLOSE			3
#define GLINK_CMD_OPEN_ACK		4
#define GLINK_CMD_INTENT		5
#define GLINK_CMD_RX_DONE		6
#define GLINK_CMD_RX_INTENT_REQ		7
#define GLINK_CMD_RX_INTENT_REQ_ACK	8
#define GLINK_CMD_TX_DATA		9
#define GLINK_CMD_CLOSE_ACK		11
#define GLINK_CMD_TX_DATA_CONT		12
#define GLINK_CMD_READ_NOTIF		13
#define GLINK_CMD_RX_DONE_W_REUSE	14
#define GLINK_CMD_SIGNALS		15
#define GLINK_MAX_DATA			2048

void glink_edge(unsigned smem_host, unsigned ipc_bit);	/* default: the ADSP (host 2, IPC bit 24) */
int glink_remote_ready(void);				/* the remote allocated its FIFO (item 480) */
int glink_init(void);
void glink_state(uint32_t s[4]);			/* tx tail, tx head, rx tail, rx head */
void glink_resync(void);
int glink_send(uint16_t cmd, uint16_t p1, uint32_t p2, const void *data, size_t len);	/* -1 = full */
size_t glink_rx_avail(void);
void glink_rx_peek(void *buf, size_t off, size_t len);
void glink_rx_advance(size_t len);
