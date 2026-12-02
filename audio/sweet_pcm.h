/* SPDX-License-Identifier: MIT */
/* From ios-sweet userspace/adsp/sweet_pcm.h (MIT); SweetOne3K: the AFE port is a parameter (was PRIMARY_MI2S_RX). */
#ifndef SWEET_PCM_H
#define SWEET_PCM_H
#include "sweet_apr.h"
/* Bounded, silent playback probe. No amplifier, GPIO or firmware operations.
 * Caller owns DMA until done, !failed and !mapped; an uncertain timeout retains it. */
#define SWEET_PCM_PERIOD 1920u /* 480 stereo s16 frames = 10 ms at 48 kHz */
#define SWEET_PCM_STRIDE 4096u
#define SWEET_PCM_MAP_BYTES 32768u /* known-working reference PCM map window */
#define SWEET_PCM_SLOTS 8u /* 8 x 10 ms queued at the DSP: covers ~30 ms late wakes; 8 x 4 KiB = map window */
#define SWEET_PCM_LIMIT 100u
/* Unique write tokens for ~31 days at10ms; explicit service mode only. */
#define SWEET_PCM_STREAM_LIMIT 0x0fffffffu
struct sweet_pcm {
    unsigned step, waiting, mapped, copp_open, stream_open, failed, done;
    unsigned sent, completed, inflight, limit;
    uint32_t token, pending_op, handle, copp, status;
    uint64_t dsp, deadline;
    unsigned busy,adm_default;
    unsigned max_inflight; /* writes queued at the DSP at once (latency); SWEET_PCM_SLOTS by default */
    unsigned perf;         /* 0 legacy, 1 low latency (ASM 0x10000000 + ADM 0x2000, as q6asm/q6adm LOW_LATENCY_PCM_MODE) */
    uint32_t period;       /* bytes per WRITE (<= SWEET_PCM_STRIDE); SWEET_PCM_PERIOD by default */
    uint32_t write_token[SWEET_PCM_SLOTS];
    uint16_t port, port_index;  /* AFE port the COPP opens on, and its q6afe index (ADM open token) */
};
void sweet_pcm_init(struct sweet_pcm *s,uint64_t dsp,uint16_t port,uint16_t port_index);
/* Before first map only; bound write-token uniqueness and playback duration. */
int sweet_pcm_set_limit(struct sweet_pcm *s,unsigned periods);
/* next command, after start or a matching response; 0 if waiting/done. */
size_t sweet_pcm_next(struct sweet_pcm *s,uint8_t *out,size_t cap,uint64_t now);
/* 1 accepted, 0 unrelated, -1 malformed/matching failure (teardown scheduled). */
int sweet_pcm_receive(struct sweet_pcm *s,const uint8_t *packet,size_t n);
void sweet_pcm_abort(struct sweet_pcm *s,uint32_t status);
void sweet_pcm_poll(struct sweet_pcm *s,uint64_t now);
/* SweetOne3K streaming: the slot the next WRITE will use (fill it first), or -1 if no write is due now. */
int sweet_pcm_free_slot(const struct sweet_pcm *s);
int sweet_pcm_streaming(const struct sweet_pcm *s);	/* in the write phase (writes go out only when filled) */
/* Stop after the queued writes complete, then the usual teardown (pause, close, ADM close, unmap). */
void sweet_pcm_stop(struct sweet_pcm *s);
#endif
