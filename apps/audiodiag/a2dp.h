#pragma once
#include <stdint.h>

/*
 * Backing track over Bluetooth (B3), shared by three cores through the engine's non-cacheable region:
 *   Bluetooth core (MMU off, platform/bthost.c): A2DP media packets (SBC frames) -> pkt[] slots
 *   engine core (cpu6, caches on): SBC decoding (third_party/android-sbc) -> pcm[] (stereo, the stream's rate)
 *   engine core: resampling to 48 kHz (Catmull-Rom) with a clock servo -> out[] (cpu0, uncached, only adds it)
 *   cpu0 (MMU off): mixes out[] under the guitar (passthru.c); run 1 resampled on cpu0 and starved the DSP
 * Each ring has one writer and one reader; heads and tails are free-running counters.
 */
#define A2DP_OFF	0x200000u		/* from ENG_NC_PA (staging area: 0x100000 + 0x40000) */
#define A2DP_SLOTS	64u			/* media packets, power of two */
#define A2DP_SLOT	1024u			/* bytes of SBC frames per packet (L2CAP MTU 1024 less the headers) */
#define A2DP_PCM	32768u			/* stereo frames, power of two (0.74 s at 44.1 kHz) */
#define A2DP_OUT	4096u			/* the track at 48 kHz for cpu0 (L | R << 16), power of two */
#define A2DP_AHEAD	960u			/* frames the engine keeps ready for cpu0 (20 ms) */

enum { BTS_OFF, BTS_WAITING, BTS_CONNECTED, BTS_STREAMING };

struct a2dp_ex {
	/* Bluetooth core -> engine, cpu0, UI */
	volatile uint32_t pkt_head, rate, epoch, state;	/* epoch: +1 per AVDTP START (the decoder restarts) */
	volatile uint32_t pkt_dropped;			/* packets the engine had no slot for */
	volatile uint32_t ctl_open;			/* the PC's control channel is open */
	/* engine -> cpu0 */
	volatile uint32_t pkt_tail, pcm_head;
	volatile uint32_t dec_frames, dec_errors, pcm_overrun, dec_max_ticks, dec_rate, dec_channels;
	volatile uint32_t pcm_tail;			/* the resampler's read position (engine) */
	volatile uint32_t out_head;			/* engine -> cpu0 */
	volatile uint32_t trk_starts, trk_underruns, trk_resyncs, trk_frames;
	volatile int32_t trk_ppm, trk_ppm_min, trk_ppm_max;
	/* cpu0 -> engine */
	volatile uint32_t out_tail;
	volatile uint32_t out[A2DP_OUT];
	volatile uint32_t len[A2DP_SLOTS];
	volatile uint8_t pkt[A2DP_SLOTS][A2DP_SLOT];
	volatile int16_t pcm[A2DP_PCM * 2];
};
