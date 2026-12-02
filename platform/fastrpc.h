#pragma once
#include <stddef.h>
#include <stdint.h>

/*
 * FastRPC over GLINK "fastrpcglink-apps-dsp", bare metal: attach to the ADSP's root PD, open and serve its
 * adsp_default_listener, then the same for the static sensors PD, answering the PDs' reverse calls (apps_remotectl,
 * apps_std file access) from platform/sensorfs. Without this the sensors PD never finishes its initialization and
 * its dog takes the whole ADSP down ~40 s after boot (passthru run 1).
 * Port of ios-sweet userspace/wifi/patches/0010 fastrpc.c (step 6: root + sensors PD, OBSERVED working there with
 * the phone's vendor sensor files: registry rebuilt, 0 ERR-FATAL), itself after sunfish/downstream adsprpc.c and
 * quic/fastrpc. Polled, one invoke in flight per session; replies arrive through fastrpc_rx from the edge.
 */
#define FASTRPC_DMA_SIZE	0x80000u	/* both sessions, half each */

typedef int (*fastrpc_send_fn)(const void *pkt, size_t n);

/* dma: the CPU's view of the buffer, dsp: the address the DSP uses (SMMU IOVA with stream alias). */
int fastrpc_start(fastrpc_send_fn send, uint8_t *dma, uint64_t dsp, int verbose);
void fastrpc_rx(const uint8_t *p, size_t n);

struct fastrpc_state {
	int root, sns;			/* 0 off, 1 attach, 2 remotectl open, 3 register, 4 init2, 5 serving, 6 stopped */
	uint32_t root_calls, sns_calls, invokes, errors, std_calls, ctl_calls, other_calls, dropped;
};
void fastrpc_state(struct fastrpc_state *s);
const char *fastrpc_state_name(int st);
void fastrpc_summary(void);		/* per-method counts (kprintf) */
