/*
 * GLINK SMEM FIFO transport, polled (Linux qcom_glink_smem.c layout). Adapted from ios-flame's phone/wifi/glink.c
 * (MIT, (c) 2026 dipa-studio) with ios-sweet's edge/resync additions. Device memory: whole 32-bit words only.
 * Items: 478 descriptors {tx tail, tx head, rx tail, rx head} (ours = tx), 479 our FIFO, 480 the remote's FIFO.
 */
#include "glink.h"
#include "qcom.h"
#include "smem.h"

#define DESC_ITEM	478
#define FIFO_TX_ITEM	479
#define FIFO_RX_ITEM	480

static unsigned g_host = SMEM_HOST_ADSP, g_ipc = IPC_ADSP_GLINK;
static uint64_t desc, tx_fifo, rx_fifo;
static uint32_t tx_len, rx_len;

#define TX_TAIL	(desc + 0)
#define TX_HEAD	(desc + 4)
#define RX_TAIL	(desc + 8)
#define RX_HEAD	(desc + 12)

void glink_edge(unsigned smem_host, unsigned ipc_bit)
{
	g_host = smem_host;
	g_ipc = ipc_bit;
}

int glink_remote_ready(void)
{
	uint64_t pa;
	uint32_t len;
	return smem_get(g_host, FIFO_RX_ITEM, &pa, &len) == 0;
}

/* Map the items; keep the peer's ends (the ADSP re-initializes its descriptors right after PAS). */
int glink_init(void)
{
	if (smem_alloc(g_host, DESC_ITEM, 32, &desc) || smem_alloc(g_host, FIFO_TX_ITEM, 16384, &tx_fifo) ||
	    smem_get(g_host, FIFO_TX_ITEM, &tx_fifo, &tx_len))
		return -1;
	if (smem_get(g_host, FIFO_RX_ITEM, &rx_fifo, &rx_len))
		return -2;
	return 0;
}

void glink_state(uint32_t s[4])
{
	s[0] = rd32(TX_TAIL), s[1] = rd32(TX_HEAD), s[2] = rd32(RX_TAIL), s[3] = rd32(RX_HEAD);
}

void glink_resync(void)
{
	uint32_t rh = rd32(RX_HEAD), rt = rd32(RX_TAIL), tt = rd32(TX_TAIL);
	if (rh >= rx_len)
		rh = 0;
	if (rt >= rx_len || rh < rt)
		wr32(RX_TAIL, rh);	/* a backwards head: the pool was re-initialized, drop the stale ring */
	if (tt >= tx_len)
		tt = 0;
	wr32(TX_HEAD, tt);		/* nothing sent yet: start where the peer's tail is */
	dsb();
}

int glink_send(uint16_t cmd, uint16_t p1, uint32_t p2, const void *data, size_t len)
{
	static uint8_t buf[8 + GLINK_MAX_DATA + 8];
	size_t n = 8 + len, padded = (n + 7) & ~(size_t)7;
	if (padded > sizeof(buf))
		return -1;
	buf[0] = (uint8_t)cmd, buf[1] = (uint8_t)(cmd >> 8);
	buf[2] = (uint8_t)p1, buf[3] = (uint8_t)(p1 >> 8);
	for (int i = 0; i < 4; i++)
		buf[4 + i] = (uint8_t)(p2 >> (8 * i));
	const uint8_t *d = data;
	for (size_t i = 0; i < len; i++)
		buf[8 + i] = d[i];
	for (size_t i = n; i < padded; i++)
		buf[i] = 0;
	uint32_t head = rd32(TX_HEAD), tail = rd32(TX_TAIL);
	if (head >= tx_len || tail >= tx_len || (head & 7))
		return -2;
	uint32_t avail = tail <= head ? tx_len - head + tail : tail - head;
	if (avail < padded + 16)
		return -1;	/* full: poll and retry */
	for (size_t i = 0; i < padded; i += 4) {
		uint32_t w = buf[i] | buf[i + 1] << 8 | buf[i + 2] << 16 | (uint32_t)buf[i + 3] << 24;
		wr32(tx_fifo + head, w);
		head += 4;
		if (head >= tx_len)
			head -= tx_len;
	}
	dsb();
	wr32(TX_HEAD, head);
	ipc_kick(g_ipc);
	return 0;
}

size_t glink_rx_avail(void)
{
	uint32_t head = rd32(RX_HEAD), tail = rd32(RX_TAIL);
	if (head >= rx_len || tail >= rx_len)
		return 0;
	return head < tail ? rx_len - tail + head : head - tail;
}

void glink_rx_peek(void *buf, size_t off, size_t len)
{
	uint32_t t = rd32(RX_TAIL) + (uint32_t)off;
	if (t >= rx_len)
		t -= rx_len;
	uint8_t *b = buf;
	for (size_t i = 0; i < len; i++) {
		b[i] = (uint8_t)(rd32(rx_fifo + (t & ~3u)) >> (8 * (t & 3)));
		if (++t >= rx_len)
			t = 0;
	}
}

void glink_rx_advance(size_t len)
{
	uint32_t t = rd32(RX_TAIL) + (uint32_t)len;
	if (t >= rx_len)
		t -= rx_len;
	wr32(RX_TAIL, t);
}
