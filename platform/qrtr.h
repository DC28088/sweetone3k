#pragma once
#include <stdint.h>
#include <stddef.h>

struct qrtr_stats {
	unsigned hello, lookups, servers, pd_lookups, pd_failures, tftp_requests;
};
extern struct qrtr_stats qrtr_stats;

void qrtr_rx(const uint8_t *pkt, size_t n);	/* one QRTR packet from the ADSP's IPCRTR channel */
