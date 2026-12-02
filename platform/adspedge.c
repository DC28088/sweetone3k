/*
 * The ADSP's GLINK edge ("lpass"): channels, intents and dispatch to QRTR (IPCRTR) and APR (apr_audio_svc).
 * Adapted from ios-sweet's wland adspedge.c, itself ported from ios-flame sunfish adspboot.c (MIT). The ADSP opens
 * its channels; every remote OPEN is acked and opened back the same way, which makes the channel bidirectional.
 * Polled; logs compact lines to the framebuffer console.
 */
#include "adspedge.h"
#include "fb.h"
#include "glink.h"
#include "sys.h"
#include "usbnet.h"
#include <string.h>

#define NCHAN		8
#define NRINT		64
#define NPEND		8
#define PKT_MAX		1024
#define RX_MAX		8192
#define NLOCAL		8
#define FEAT_REUSE	1

struct chan {
	char name[32];
	uint16_t rcid, lcid;
	uint32_t r_iid[NRINT], r_isz[NRINT];
	uint8_t r_use[NRINT];
	int r_n, l_n, up;
	uint32_t nrx;
	uint8_t rx[RX_MAX];
	size_t rx_have;
	uint32_t rx_iid;
	uint8_t pend[NPEND][PKT_MAX];
	uint32_t pend_len[NPEND];
	int npend;
};

static struct chan ch[NCHAN];
static int nch;
static uint32_t our_iid = 100;
static struct chan *ipcrtr, *apr_chan, *rpc_chan;
static edge_rx_fn qrtr_cb, apr_cb, rpc_cb;
static uint64_t t_start;

static uint64_t now_ms(void) { return ms_since(t_start); }

static struct chan *by_rcid(uint16_t rcid)
{
	for (int i = 0; i < nch; i++)
		if (ch[i].rcid == rcid)
			return &ch[i];
	return 0;
}

static struct chan *by_lcid(uint16_t lcid)
{
	for (int i = 0; i < nch; i++)
		if (ch[i].lcid == lcid)
			return &ch[i];
	return 0;
}

static int send_cmd(uint16_t cmd, uint16_t p1, uint32_t p2, const void *data, size_t len)
{
	for (int i = 0; i < 1000; i++) {
		if (!glink_send(cmd, p1, p2, data, len))
			return 0;
		delay_ms(2);
	}
	kprintf("GLINK TX FIFO STUCK (CMD %u)\n", cmd);
	return -1;
}

static void give_intents(struct chan *c, int n, uint32_t sz)
{
	while (n > 0) {
		int k = n > 4 ? 4 : n;
		uint32_t e[8];
		for (int i = 0; i < k; i++)
			e[2 * i] = sz, e[2 * i + 1] = our_iid++;
		if (send_cmd(GLINK_CMD_INTENT, c->lcid, (uint32_t)k, e, (size_t)8 * k))
			return;
		c->l_n += k;
		n -= k;
	}
}

static int chan_send(struct chan *c, const void *pkt, size_t n)
{
	if (!c || !c->up || n > PKT_MAX)
		return -1;
	int i;
	for (i = 0; i < c->r_n; i++)
		if (!c->r_use[i] && c->r_isz[i] >= n)
			break;
	if (i >= c->r_n) {
		if (c->npend >= NPEND)
			return -2;
		memcpy(c->pend[c->npend], pkt, n);
		c->pend_len[c->npend++] = (uint32_t)n;
		send_cmd(GLINK_CMD_RX_INTENT_REQ, c->lcid, (uint32_t)n, 0, 0);
		return 0;
	}
	c->r_use[i] = 1;
	static uint8_t b[8 + PKT_MAX];
	uint32_t cl[2] = { (uint32_t)n, 0 };
	memcpy(b, cl, 8);
	memcpy(b + 8, pkt, n);
	if (send_cmd(GLINK_CMD_TX_DATA, c->lcid, c->r_iid[i], b, 8 + n)) {
		c->r_use[i] = 0;
		return -1;
	}
	return 0;
}

static void flush_pend(struct chan *c)
{
	int n = c->npend;
	c->npend = 0;
	for (int i = 0; i < n; i++)
		chan_send(c, c->pend[i], c->pend_len[i]);
}

/* One command from the ADSP; 0 = incomplete (wait), 1 = consumed, -1 = bad. */
static int pump_one(void)
{
	if (glink_rx_avail() < 8)
		return 0;
	uint8_t h8[8];
	glink_rx_peek(h8, 0, 8);
	uint16_t cmd = (uint16_t)(h8[0] | h8[1] << 8), p1 = (uint16_t)(h8[2] | h8[3] << 8);
	uint32_t p2 = h8[4] | h8[5] << 8 | h8[6] << 16 | (uint32_t)h8[7] << 24;
	size_t n = 8;
	struct chan *c = by_rcid(p1);

	switch (cmd) {
	case GLINK_CMD_VERSION:
		if (!p1 && !p2)
			break;	/* a zero slot exposed by the peer's descriptor reset */
		kprintf("%5lu GLINK REMOTE VERSION %u FEAT %x\n", now_ms(), p1, p2);
		send_cmd(GLINK_CMD_VERSION_ACK, 1, p2 & FEAT_REUSE, 0, 0);
		break;
	case GLINK_CMD_VERSION_ACK:
		kprintf("%5lu GLINK VERSION ACKED (%u, %x)\n", now_ms(), p1, p2);
		break;
	case GLINK_CMD_OPEN: {
		if (p2 > 1024)
			return -1;
		n = 8 + ((p2 + 7) & ~7u);
		if (glink_rx_avail() < n)
			return 0;
		char name[32] = { 0 };
		glink_rx_peek(name, 8, p2 < 31 ? p2 : 31);
		kprintf("%5lu OPEN \"%s\"\n", now_ms(), name);
		if (!c && nch < NCHAN) {
			c = &ch[nch];
			memset(c, 0, sizeof(*c));
			memcpy(c->name, name, sizeof(c->name));
			c->rcid = p1;
			c->lcid = (uint16_t)(++nch);
			send_cmd(GLINK_CMD_OPEN_ACK, c->rcid, 0, 0, 0);
			size_t l = strlen(c->name) + 1;
			send_cmd(GLINK_CMD_OPEN, c->lcid, (uint32_t)l, c->name, l);
		}
		break;
	}
	case GLINK_CMD_OPEN_ACK:
		c = by_lcid(p1);
		if (c && !c->up) {
			c->up = 1;
			give_intents(c, 4, 4096);
			if (!strcmp(c->name, "IPCRTR"))
				ipcrtr = c;
			else if (!strcmp(c->name, "apr_audio_svc"))
				apr_chan = c;
			else if (!strcmp(c->name, "fastrpcglink-apps-dsp"))
				rpc_chan = c;
		}
		break;
	case GLINK_CMD_CLOSE:
		kprintf("%5lu REMOTE CLOSE %s\n", now_ms(), c ? c->name : "?");
		send_cmd(GLINK_CMD_CLOSE_ACK, p1, 0, 0, 0);
		if (c)
			c->up = 0;
		break;
	case GLINK_CMD_INTENT:
		if (p2 > 64)
			return -1;
		n = 8 + 8 * (size_t)p2;
		if (glink_rx_avail() < n)
			return 0;
		for (uint32_t i = 0; c && i < p2; i++) {
			uint32_t e[2];
			glink_rx_peek(e, 8 + 8 * i, 8);
			if (c->r_n < NRINT) {
				c->r_isz[c->r_n] = e[0];
				c->r_use[c->r_n] = 0;
				c->r_iid[c->r_n++] = e[1];
			}
		}
		if (c)
			flush_pend(c);
		break;
	case GLINK_CMD_RX_INTENT_REQ:
		if (c) {
			uint32_t sz = p2 > RX_MAX ? RX_MAX : (p2 < 4096 ? 4096 : p2);
			send_cmd(GLINK_CMD_RX_INTENT_REQ_ACK, c->lcid, 1, 0, 0);
			give_intents(c, 1, sz);
		} else {
			send_cmd(GLINK_CMD_RX_INTENT_REQ_ACK, 0, 0, 0, 0);
		}
		break;
	case GLINK_CMD_TX_DATA:
	case GLINK_CMD_TX_DATA_CONT: {
		if (glink_rx_avail() < 16)
			return 0;
		uint32_t cl[2];
		glink_rx_peek(cl, 8, 8);
		if (cl[0] > RX_MAX)
			return -1;
		n = (16 + cl[0] + 7) & ~(size_t)7;
		if (glink_rx_avail() < n)
			return 0;
		if (cmd == GLINK_CMD_TX_DATA && c) {
			c->rx_have = 0;
			c->rx_iid = p2;
			c->l_n--;
		}
		if (c && c->rx_have + cl[0] <= RX_MAX) {
			glink_rx_peek(c->rx + c->rx_have, 16, cl[0]);
			c->rx_have += cl[0];
		}
		if (!cl[1] && c) {
			c->nrx++;
			send_cmd(GLINK_CMD_RX_DONE_W_REUSE, c->lcid, c->rx_iid, 0, 0);
			c->l_n++;
			while (c->l_n < NLOCAL)
				give_intents(c, NLOCAL - c->l_n > 4 ? 4 : NLOCAL - c->l_n, 4096);
			if (c == ipcrtr && qrtr_cb)
				qrtr_cb(c->rx, c->rx_have);
			else if (c == apr_chan && apr_cb)
				apr_cb(c->rx, c->rx_have);
			else if (c == rpc_chan && rpc_cb)
				rpc_cb(c->rx, c->rx_have);
			c->rx_have = 0;
		}
		break;
	}
	case GLINK_CMD_RX_DONE:
	case GLINK_CMD_RX_DONE_W_REUSE: {
		if (!c)
			break;
		int i;
		for (i = 0; i < c->r_n; i++)
			if (c->r_iid[i] == p2 && c->r_use[i])
				break;
		if (i >= c->r_n)
			break;
		if (cmd == GLINK_CMD_RX_DONE_W_REUSE) {
			c->r_use[i] = 0;
		} else {
			c->r_n--;
			c->r_iid[i] = c->r_iid[c->r_n];
			c->r_isz[i] = c->r_isz[c->r_n];
			c->r_use[i] = c->r_use[c->r_n];
		}
		flush_pend(c);
		break;
	}
	default:
		break;
	}
	glink_rx_advance(n);
	return 1;
}

int edge_open(unsigned settle_ms, uint64_t t0)
{
	t_start = t0;
	if (glink_init())
		return -1;
	uint32_t s[4];
	glink_state(s);
	kprintf("%5lu GLINK DESC TX %u/%u RX %u/%u\n", now_ms(), s[0], s[1], s[2], s[3]);
	delay_ms(settle_ms);	/* the ADSP resets its descriptors shortly after PAS (ios-sweet 0010) */
	glink_resync();
	glink_state(s);
	kprintf("%5lu AFTER %u MS: TX %u/%u RX %u/%u\n", now_ms(), settle_ms, s[0], s[1], s[2], s[3]);
	return send_cmd(GLINK_CMD_VERSION, 1, FEAT_REUSE, 0, 0);
}

void edge_poll(unsigned ms)
{
	uint64_t t0 = ticks();
	do {
		while (pump_one() > 0)
			;
		usbnet_poll();
	} while (ms_since(t0) < ms);
}

void edge_set_rx(edge_rx_fn qrtr, edge_rx_fn apr) { qrtr_cb = qrtr, apr_cb = apr; }
int edge_ipcrtr_up(void) { return ipcrtr && ipcrtr->up; }
int edge_apr_up(void) { return apr_chan && apr_chan->up; }
int edge_ipcrtr_send(const void *pkt, size_t n) { return chan_send(ipcrtr, pkt, n); }
int edge_apr_send(const void *pkt, size_t n) { return chan_send(apr_chan, pkt, n); }
void edge_set_rpc_rx(edge_rx_fn rpc) { rpc_cb = rpc; }
int edge_rpc_up(void) { return rpc_chan && rpc_chan->up; }
int edge_rpc_send(const void *pkt, size_t n) { return chan_send(rpc_chan, pkt, n); }
uint64_t edge_ms(void) { return now_ms(); }

void edge_summary(void)
{
	kprintf("CHANNELS %d:", nch);
	for (int i = 0; i < nch; i++)
		kprintf(" %s%s(%u)", ch[i].name, ch[i].up ? "" : "!", ch[i].nrx);
	fb_putc('\n');
}
