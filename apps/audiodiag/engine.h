#pragma once
#include <stdint.h>

/*
 * The passthru engine core (cpu6, Kryo Gold / A76): TONE3000 A2-Full NAM engine with its own MMU on, while cpu0
 * and the others run with theirs off. Shared data lives at ENG_NC_PA (non-cacheable on the engine core, a Device
 * access for the MMU-off cores); the engine's private data (stack, .namb copy, weights, state) at ENG_WB_PA,
 * write-back on the engine core only. Integers only here: main.c is built without FP registers.
 */
#define ENG_RING	4096u		/* samples, power of two */
#define ENG_BLOCK	48		/* frames per nam_a2full_process call (the M4 golden-test size) */

enum { ENG_OFF, ENG_LOADING, ENG_READY, ENG_STOPPED, ENG_FAILED };
enum { ENG_NONE, ENG_A2FULL, ENG_A2LITE };

/* A capture to load is staged at ENG_NC_PA + ENG_STAGE_OFF (non-cacheable: the writer can be any MMU-off core) and
 * requested by load_req = load_done + 1; the engine answers load_done = load_req with load_status (namb_status_t
 * or 100+ for an engine error). It keeps the previous capture running when a load fails. */
#define ENG_STAGE_OFF	0x100000u
#define ENG_STAGE_MAX	0x40000u

struct eng_ex {
	/* cpu0 -> engine */
	volatile uint32_t stop;
	volatile uint32_t in_gain_q16, out_gain_q16;	/* applied to the model's input / output (65536 = 1.0) */
	volatile uint32_t load_req, load_len;		/* a staged .namb to load (see ENG_STAGE_OFF) */
	volatile uint32_t in_head;			/* written by cpu0 */
	volatile uint32_t out_tail;			/* written by cpu0 */
	/* engine -> cpu0 */
	volatile uint32_t state, err, namb_status, weight_count;
	volatile uint32_t load_done, kind, loads, load_ticks;	/* kind: ENG_A2FULL / ENG_A2LITE now running */
	volatile uint32_t in_tail, out_head;
	volatile uint32_t blocks, clipped, in_overrun;
	volatile uint32_t blk_max_ticks, blk_last_ticks, prewarm_ticks;
	volatile uint64_t blk_sum_ticks;
	volatile int16_t in[ENG_RING];
	volatile int16_t out[ENG_RING];
};

#define ENG_STACK_SIZE	0x10000u		/* the engine core's stack: [ENG_WB_PA, + this) */
#define ENG_DATA_OFF	0x80000u		/* weights, state, instances of both engines */

/* Runs on the engine core (from the job runner, MMU off): turns its MMU on with ttbr, serves until ex->stop,
 * turns it off again. Returns 0, or the failing step. */
int engine_job(void *ttbr);
