#pragma once
#include <stdint.h>

/*
 * The passthru UI: runs on its own core (cpu3, MMU off like cpu0), owns the screen and the touchscreen while
 * the guitar plays, and talks to the audio loop on cpu0 only through struct ui_shared (both cores see it
 * uncached). Integer only.
 */
struct ui_shared {
	/* cpu0 -> UI */
	volatile uint32_t run;			/* 1 while streaming; 0 asks the UI to finish */
	volatile uint32_t in_pk, out_pk;	/* peak |sample| (0..32767) of the last ~20 ms: model input, output */
	volatile uint32_t limited;		/* the output limiter acted in that window */
	volatile uint32_t elapsed_ms, glitches;	/* since PLAY; padded/trimmed periods + lost packets */
	volatile uint32_t dsp_lat_us;		/* last written - rendered (DSP pipeline) */
	volatile uint32_t eng_ok;		/* the NAM engine runs (else AMP cannot be selected) */
	volatile uint32_t eng_load_pm;		/* engine time per block, per mille of the block */
	volatile uint32_t touch_ok;
	/* the captures (filled by cpu0 before the UI starts); the UI stages a new one for the engine itself */
	volatile uint32_t nmodels, model_idx, model_loads;
	char model_name[16][24];
	const uint8_t *model_data[16];
	uint32_t model_len[16];
	volatile uint32_t gate_open;		/* the noise gate passes signal now */
	volatile uint32_t bt_state, bt_rate;	/* Bluetooth: BTS_* (a2dp.h), the stream's sample rate */
	volatile uint32_t trk_pk;		/* backing track peak |sample| of the last ~20 ms */
	volatile uint32_t trk_drops;		/* track underruns (the source fell behind or paused) */
	volatile uint32_t bt_pc;		/* the PC's control channel is open */
	/* Bluetooth core (PC control) -> UI */
	volatile uint32_t remote_sel;		/* capture index + 1 to switch to (the UI stages it), 0 = none */
	volatile uint32_t remote_seq;		/* +1 when the PC changed a control (the UI redraws them) */
	volatile uint32_t remote_load;		/* UI -> PC: last switch result: 0 none, 1 loading, 2 ok, 3 failed */
	/* UI -> cpu0 */
	volatile uint32_t bypass;		/* 1: clean (engine skipped) */
	volatile int32_t gain_db;		/* drive into the model (also the clean level in bypass), UI_GAIN_* */
	volatile int32_t gate_db;		/* gate threshold (10 ms mean |input|), dBFS; UI_GATE_OFF = no gate */
	volatile int32_t vol_db;		/* output level before the limiter, UI_VOL_* */
	volatile int32_t trk_db;		/* backing track level (Bluetooth), UI_TRK_*; UI_TRK_OFF = muted */
	volatile uint32_t stop_req;		/* STOP tapped */
	/* UI status */
	volatile uint32_t started, exited, frames, taps;
};

#define UI_MODELS	16
#define UI_GAIN_MIN	(-12)
#define UI_GAIN_MAX	24
#define UI_GAIN_STEP	3
#define UI_GATE_MIN	(-70)
#define UI_GATE_MAX	(-30)
#define UI_GATE_STEP	2
#define UI_GATE_OFF	(-99)		/* one step below UI_GATE_MIN */
#define UI_GATE_DEF	(-56)		/* USER, passthru B3 run 1 (hiss fixed): -56; before the fix -46 (floor -52) */
#define UI_VOL_MIN	(-24)
#define UI_VOL_MAX	12
#define UI_VOL_STEP	3
#define UI_TRK_MIN	(-30)
#define UI_TRK_MAX	6
#define UI_TRK_STEP	3
#define UI_TRK_OFF	(-99)		/* one step below UI_TRK_MIN */
#define UI_TRK_DEF	(-6)

int ui_job(void *shared);			/* the UI core's job: draws and polls touch until run == 0 */
void ui_draw_all(struct ui_shared *u);		/* full layout (also used by the host preview) */
void ui_update(struct ui_shared *u, uint32_t now_ms);	/* meters/status, as the loop does */
