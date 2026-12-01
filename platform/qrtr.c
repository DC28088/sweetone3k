/*
 * QRTR on the ADSP's IPCRTR channel: HELLO, lookups, and two small servers the ADSP's PDs ask for:
 *  - pd-mapper (QMI service 0x40): the service-registry domain list, from the firmware's own adspr/adsps/adspua.jsn,
 *    as github.com/andersson/pd-mapper and ios-sweet's wland pdmapper.c (OBSERVED working with this ADSP);
 *  - TFTP (service 4096): every read is refused with "file not found" and the file name is shown (this stage only
 *    learns what the ADSP asks for; ios-sweet served sensor files here).
 * QMI wire format as Linux soc/qcom/qmi_encdec.c. Adapted from ios-flame/ios-sweet wland (MIT).
 */
#include "qrtr.h"
#include "adspedge.h"
#include "fb.h"
#include <string.h>

enum { T_DATA = 1, T_HELLO, T_BYE, T_NEW_SERVER, T_DEL_SERVER, T_DEL_CLIENT, T_RESUME_TX, T_EXIT, T_PING,
       T_NEW_LOOKUP, T_DEL_LOOKUP };

#define NODE_APPS	1
#define PORT_CTRL	0xfffffffeu
#define PDM_SERVICE	0x40
#define PDM_PORT	0x11
#define TFTP_SERVICE	4096
#define TFTP_PORT	0x12

static uint32_t remote_node = 0xffffffffu;
struct qrtr_stats qrtr_stats;

static int qsend(uint32_t type, uint32_t src_port, uint32_t dst_node, uint32_t dst_port, const void *payload, uint32_t len)
{
	static uint8_t b[32 + 1024];
	if (len > sizeof(b) - 32)
		return -1;
	uint32_t h[8] = { 1, type, NODE_APPS, src_port, 0, len, dst_node, dst_port };
	memcpy(b, h, 32);
	memcpy(b + 32, payload, len);
	uint32_t padded = (len + 3) & ~3u;
	memset(b + 32 + len, 0, padded - len);
	return edge_ipcrtr_send(b, 32 + padded);
}

static void new_server(uint32_t service, uint32_t version, uint32_t instance, uint32_t port, uint32_t dst_node,
		       uint32_t dst_port)
{
	uint32_t pkt[5] = { T_NEW_SERVER, service, (version & 0xff) | (instance << 8), NODE_APPS, port };
	qsend(T_NEW_SERVER, PORT_CTRL, dst_node, dst_port, pkt, sizeof(pkt));
}

/* ---- QMI ---- */

struct qmi_buf {
	uint8_t b[768];
	size_t n;
};

static void qmi_start(struct qmi_buf *q, uint8_t type, uint16_t txn, uint16_t id)
{
	q->b[0] = type;
	memcpy(q->b + 1, &txn, 2);
	memcpy(q->b + 3, &id, 2);
	q->n = 7;
}

static void qmi_tlv(struct qmi_buf *q, uint8_t t, const void *v, uint16_t len)
{
	if (q->n + 3 + len > sizeof(q->b))
		return;
	q->b[q->n] = t;
	memcpy(q->b + q->n + 1, &len, 2);
	memcpy(q->b + q->n + 3, v, len);
	q->n += 3 + len;
}

static size_t qmi_finish(struct qmi_buf *q)
{
	uint16_t len = (uint16_t)(q->n - 7);
	memcpy(q->b + 5, &len, 2);
	return q->n;
}

static const uint8_t *qmi_get(const uint8_t *tlv, uint16_t tl, uint8_t t, uint16_t *len)
{
	for (uint32_t o = 0; o + 3 <= tl;) {
		uint16_t l = (uint16_t)(tlv[o + 1] | tlv[o + 2] << 8);
		if (o + 3 + l > tl)
			break;
		if (tlv[o] == t) {
			*len = l;
			return tlv + o + 3;
		}
		o += 3 + l;
	}
	return 0;
}

/* ---- pd-mapper ---- */

struct pd_entry {
	char service[20], domain[24];
};
/* adspr.jsn, adsps.jsn, adspua.jsn (qmi_instance_id 74) */
static const struct pd_entry pd_db[4] = {
	{ "tms/servreg", "msm/adsp/root_pd" },
	{ "tms/servreg", "msm/adsp/sensor_pd" },
	{ "tms/servreg", "msm/adsp/audio_pd" },
	{ "avs/audio", "msm/adsp/audio_pd" },
};

static void pdmapper(uint32_t node, uint32_t port, const uint8_t *d, uint32_t n)
{
	if (n < 7 || d[0] != 0)
		return;
	uint16_t txn = (uint16_t)(d[1] | d[2] << 8), id = (uint16_t)(d[3] | d[4] << 8), tl = (uint16_t)(d[5] | d[6] << 8);
	if (tl > n - 7)
		tl = (uint16_t)(n - 7);
	const uint8_t *tlv = d + 7;
	static struct qmi_buf q;
	qmi_start(&q, 2, txn, id);
	uint16_t res_ok[2] = { 0, 0 }, res_bad[2] = { 1, 0x47 };
	if (id == 0x24) {	/* PD failure report: service name + reason */
		uint16_t l1 = 0, l2 = 0;
		const uint8_t *svc = qmi_get(tlv, tl, 1, &l1), *why = qmi_get(tlv, tl, 2, &l2);
		fb_color(C_RED);
		fb_puts("PD FAILURE ");
		for (uint16_t i = 0; svc && i < l1 && i < 30; i++)
			fb_putc((char)svc[i]);
		fb_puts(": ");
		for (uint16_t i = 0; why && i < l2 && i < 60; i++)
			fb_putc((char)why[i]);
		fb_putc('\n');
		fb_color(C_WHITE);
		qrtr_stats.pd_failures++;
		qmi_tlv(&q, 2, res_ok, 4);
	} else if (id != 0x21) {	/* not GET_DOMAIN_LIST */
		qmi_tlv(&q, 2, res_bad, 4);
	} else {
		uint16_t l = 0;
		const uint8_t *p = qmi_get(tlv, tl, 1, &l);
		char name[40] = { 0 };
		if (p)
			memcpy(name, p, l < 39 ? l : 39);
		uint32_t offset = 0;
		uint16_t ol;
		const uint8_t *op = qmi_get(tlv, tl, 0x10, &ol);
		if (op && ol >= 4)
			memcpy(&offset, op, 4);
		static uint8_t list[256];
		size_t o = 1;
		uint16_t total = 0;
		list[0] = 0;
		for (unsigned i = 0; i < 4; i++) {
			if (strcmp(pd_db[i].service, name) || total++ < offset)
				continue;
			uint8_t nl = (uint8_t)strlen(pd_db[i].domain);
			list[o++] = nl;
			memcpy(list + o, pd_db[i].domain, nl);
			o += nl;
			uint32_t inst = 74;
			memcpy(list + o, &inst, 4);
			o += 4;
			list[o++] = 0;
			memset(list + o, 0, 4);
			o += 4;
			list[0]++;
		}
		kprintf("%5lu PD-MAPPER \"%s\" -> %u\n", edge_ms(), name, total);
		qrtr_stats.pd_lookups++;
		uint16_t rev = 1;
		qmi_tlv(&q, 2, res_ok, 4);
		qmi_tlv(&q, 0x10, &total, 2);
		qmi_tlv(&q, 0x11, &rev, 2);
		qmi_tlv(&q, 0x12, list, (uint16_t)o);
	}
	qsend(T_DATA, PDM_PORT, node, port, q.b, (uint32_t)qmi_finish(&q));
}

/* ---- TFTP: refuse, but show the name ---- */

static void tftp(uint32_t node, uint32_t port, const uint8_t *d, uint32_t n)
{
	if (n < 4)
		return;
	uint16_t op = (uint16_t)(d[0] << 8 | d[1]);
	if (op == 1 || op == 2) {	/* RRQ / WRQ */
		fb_puts(op == 1 ? "      TFTP READ " : "      TFTP WRITE ");
		for (uint32_t i = 2; i < n && i < 60 && d[i]; i++)
			fb_putc((char)d[i]);
		fb_putc('\n');
		qrtr_stats.tftp_requests++;
		static const char msg[] = "file not found";
		uint8_t b[4 + sizeof(msg)] = { 0, 5, 0, 1 };	/* ERROR, code 1 */
		memcpy(b + 4, msg, sizeof(msg));
		qsend(T_DATA, TFTP_PORT, node, port, b, sizeof(b));
	}
}

/* ---- dispatch ---- */

void qrtr_rx(const uint8_t *p, size_t n)
{
	if (n < 32)
		return;
	uint32_t h[8];
	memcpy(h, p, 32);
	if (h[0] != 1)
		return;
	uint32_t type = h[1], src_node = h[2], src_port = h[3], confirm = h[4], size = h[5], dst_port = h[7];
	const uint8_t *d = p + 32;
	uint32_t dn = n - 32 < size ? (uint32_t)(n - 32) : size;
	if (type == T_DATA) {
		if (confirm) {
			uint32_t pkt[5] = { T_RESUME_TX, h[6], dst_port, 0, 0 };
			qsend(T_RESUME_TX, dst_port, src_node, src_port, pkt, sizeof(pkt));
		}
		if (dst_port == PDM_PORT)
			pdmapper(src_node, src_port, d, dn);
		else if (dst_port == TFTP_PORT || (dst_port >= 0x100 && dst_port < 0x108))
			tftp(src_node, src_port, d, dn);
		return;
	}
	uint32_t w[5] = { 0, 0, 0, 0, 0 };
	memcpy(w, d, dn < sizeof(w) ? dn : sizeof(w));
	if (w[0] == T_HELLO) {
		remote_node = src_node;
		uint32_t hello[5] = { T_HELLO, 0, 0, 0, 0 };
		qsend(T_HELLO, PORT_CTRL, src_node, PORT_CTRL, hello, sizeof(hello));
		new_server(PDM_SERVICE, 1, 1, PDM_PORT, src_node, PORT_CTRL);
		new_server(TFTP_SERVICE, 1, 0, TFTP_PORT, src_node, PORT_CTRL);
		qrtr_stats.hello = 1;
		kprintf("%5lu QRTR HELLO FROM NODE %u; PD-MAPPER + TFTP ANNOUNCED\n", edge_ms(), src_node);
	} else if (w[0] == T_NEW_LOOKUP) {
		if (w[1] == PDM_SERVICE)
			new_server(PDM_SERVICE, 1, 1, PDM_PORT, src_node, src_port);
		else if (w[1] == TFTP_SERVICE)
			new_server(TFTP_SERVICE, 1, 0, TFTP_PORT, src_node, src_port);
		uint32_t end[5] = { T_NEW_SERVER, 0, 0, 0, 0 };
		qsend(T_NEW_SERVER, PORT_CTRL, src_node, src_port, end, sizeof(end));
		qrtr_stats.lookups++;
		if (qrtr_stats.lookups <= 6)
			kprintf("%5lu QRTR LOOKUP SERVICE %u\n", edge_ms(), w[1]);
	} else if (w[0] == T_NEW_SERVER && w[1]) {
		qrtr_stats.servers++;
		if (qrtr_stats.servers <= 6)
			kprintf("%5lu ADSP SERVER %u INST %x\n", edge_ms(), w[1], w[2] >> 8);
	}
}
