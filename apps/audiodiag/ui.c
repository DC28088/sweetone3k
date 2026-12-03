/* The passthru UI (see ui.h): layout, touch buttons, level meters, controls, status. UI core, MMU off. */
#include <stdint.h>
#include <string.h>
#include "ui.h"
#include "../../platform/fb.h"
#include "../../platform/touch.h"
#ifndef UI_HOST
#include "../../platform/sys.h"
#include "../../platform/mmu.h"
#include "engine.h"
#define EXC ((struct eng_ex *)ENG_NC_PA)
#endif

#define BG		0xff101418u
#define PANEL		0xff1c2228u
#define BTN		0xff2c343du
#define GREY		0xff8a949eu
#define WHITE		0xffffffffu
#define AMP_ON		0xff1e7a3cu
#define AMP_OFF		0xff3a4048u
#define STOP_C		0xff8c2020u
#define M_BG		0xff262c33u
#define M_GREEN		0xff2ecc5au
#define M_YELLOW	0xffe8c020u
#define M_RED		0xffe83a2eu

/* layout (1080 x 2400 portrait) */
#define BTN_X		90
#define BTN_W		900
#define MODEL_Y		260
#define MODEL_H		170
#define AMP_Y		470
#define AMP_H		290
#define MET_X		250
#define MET_W		740
#define MET_H		80
#define IN_Y		810
#define OUT_Y		930
#define LAMP_Y		1080
#define CTL_Y		1170			/* first control row */
#define CTL_H		150			/* row pitch */
#define CTL_BH		124			/* button height */
#define CTL_BW		170			/* - / + button width */
#define STAT_Y		1790
#define STAT_H		190
#define STOP_Y		2010
#define STOP_H		250
#define DB_RANGE	48			/* meters show -48..0 dBFS */

enum { C_GAIN, C_GATE, C_VOL, C_TRK, NCTL };

#define SEL_W		150			/* capture selector buttons on the model card */

static struct {
	unsigned in_hold, out_hold;
	uint32_t in_hold_t, out_hold_t, lim_t, gate_t;
	int bypass_drawn, stopping;
	uint32_t loading;			/* the engine load request in flight, 0 = none */
	uint32_t n_drawn, seq_drawn;		/* nmodels / remote_seq the screen shows */
} m;

/* -dBFS of a peak (0..32767), 1 dB steps, 0..120 */
static unsigned db_of(uint32_t x)
{
	uint64_t thr = 32768ull << 16;
	for (unsigned k = 0; k < 120; k++) {
		if (((uint64_t)x << 16) >= thr)
			return k;
		thr = thr * 58409 >> 16;		/* x 10^(-1/20) */
	}
	return 120;
}

static char *utoa(char *o, uint32_t v, unsigned width)
{
	char t[12];
	unsigned n = 0;
	do {
		t[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n < width)
		t[n++] = '0';
	while (n)
		*o++ = t[--n];
	*o = 0;
	return o;
}

static char *stoa(char *o, int32_t v)		/* signed dB with an explicit sign ("+6", "-46", "0") */
{
	if (v > 0)
		*o++ = '+';
	else if (v < 0)
		*o++ = '-', v = -v;
	return utoa(o, (uint32_t)v, 1);
}

static unsigned text_w(const char *s, unsigned scale) { return (unsigned)strlen(s) * 6 * scale; }

static void centered(unsigned y, unsigned scale, uint32_t fg, uint32_t bg, const char *s, unsigned x0, unsigned w)
{
	unsigned tw = text_w(s, scale);
	fb_text(x0 + (tw < w ? (w - tw) / 2 : 0), y, scale, fg, bg, s);
}

/* model card: < NAME > and a status line (architecture, position, or what is happening) */
static void draw_model(struct ui_shared *u, const char *line2)
{
	fb_fill(BTN_X, MODEL_Y, BTN_W, MODEL_H, PANEL);
	unsigned n = u->nmodels;
	if (n > 1) {
		fb_fill(BTN_X, MODEL_Y, SEL_W, MODEL_H, BTN);
		centered(MODEL_Y + 50, 8, WHITE, BTN, "<", BTN_X, SEL_W);
		fb_fill(BTN_X + BTN_W - SEL_W, MODEL_Y, SEL_W, MODEL_H, BTN);
		centered(MODEL_Y + 50, 8, WHITE, BTN, ">", BTN_X + BTN_W - SEL_W, SEL_W);
	}
	const char *name = n ? u->model_name[u->model_idx < n ? u->model_idx : 0] : "-";
	unsigned sc = 5;				/* the largest size that fits between the arrows */
	while (sc > 2 && text_w(name, sc) > BTN_W - 2 * SEL_W - 20)
		sc--;
	centered(MODEL_Y + 35 + (5 - sc) * 4, sc, WHITE, PANEL, name, BTN_X + SEL_W, BTN_W - 2 * SEL_W);
	centered(MODEL_Y + 110, 3, GREY, PANEL, line2, BTN_X + SEL_W, BTN_W - 2 * SEL_W);
}

static void model_line(struct ui_shared *u, char *b, unsigned kind)
{
	char *p = b;
	const char *k = kind == 1 ? "A2-FULL   " : kind == 2 ? "A2-LITE   " : "";
	memcpy(p, k, strlen(k));
	p += strlen(k);
	p = utoa(p, u->model_idx + 1, 1);
	*p++ = '/';
	utoa(p, u->nmodels, 1);
}

static void draw_amp(struct ui_shared *u)
{
	int on = !u->bypass && u->eng_ok;
	uint32_t c = on ? AMP_ON : AMP_OFF;
	fb_fill(BTN_X, AMP_Y, BTN_W, AMP_H, c);
	centered(AMP_Y + 60, 13, WHITE, c, on ? "AMP" : "BYPASS", BTN_X, BTN_W);
	centered(AMP_Y + AMP_H - 60, 4, on ? 0xffc8f0d0u : GREY, c,
		 !u->eng_ok ? "ENGINE NOT LOADED" : on ? "TAP FOR BYPASS (CLEAN)" : "TAP FOR AMP", BTN_X, BTN_W);
	m.bypass_drawn = (int)u->bypass;
}

static void draw_stop(int stopping)
{
	uint32_t c = stopping ? AMP_OFF : STOP_C;
	fb_fill(BTN_X, STOP_Y, BTN_W, STOP_H, c);
	centered(STOP_Y + 70, 12, WHITE, c, stopping ? "STOPPING" : "STOP", BTN_X, BTN_W);
}

static void draw_scale(unsigned y)
{
	static const struct { int db; const char *s; } t[] = { { 48, "-48" }, { 36, "-36" }, { 24, "-24" }, { 12, "-12" },
							      { 6, "-6" }, { 0, "0" } };
	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		unsigned x = MET_X + (unsigned)(DB_RANGE - t[i].db) * MET_W / DB_RANGE;
		fb_fill(x, y, 3, 14, GREY);
		unsigned w = text_w(t[i].s, 3);
		fb_text(x >= MET_X + w / 2 ? x - w / 2 : x, y + 20, 3, GREY, BG, t[i].s);
	}
}

/* one control row: NAME   [ - ]   VALUE   [ + ] */
static void draw_ctl(struct ui_shared *u, unsigned c)
{
	static const char *const name[NCTL] = { "GAIN", "GATE", "VOL", "TRACK" };
	unsigned y = CTL_Y + c * CTL_H;
	char b[24], *p = b;
	int32_t v = c == C_GAIN ? u->gain_db : c == C_GATE ? u->gate_db : c == C_VOL ? u->vol_db : u->trk_db;
	if ((c == C_GATE && v == UI_GATE_OFF) || (c == C_TRK && v == UI_TRK_OFF)) {
		memcpy(b, "OFF", 4);
	} else {
		p = stoa(p, v);
		memcpy(p, " DB", 4);
	}
	fb_fill(BTN_X, y, BTN_W, CTL_BH, PANEL);
	fb_text(BTN_X + 24, y + 35, 6, GREY, PANEL, name[c]);
	unsigned xm = BTN_X + 300, xp = BTN_X + BTN_W - CTL_BW;
	fb_fill(xm, y, CTL_BW, CTL_BH, BTN);
	centered(y + 26, 8, WHITE, BTN, "-", xm, CTL_BW);
	fb_fill(xp, y, CTL_BW, CTL_BH, BTN);
	centered(y + 26, 8, WHITE, BTN, "+", xp, CTL_BW);
	centered(y + 35, 6, WHITE, PANEL, b, xm + CTL_BW, xp - xm - CTL_BW);
}

static void status(struct ui_shared *u)
{
	char b[64], *p;
	uint32_t s = u->elapsed_ms / 1000;
	p = b;
	memcpy(p, "TIME ", 5), p += 5;
	p = utoa(p, s / 60, 2);
	*p++ = ':';
	p = utoa(p, s % 60, 2);
	memcpy(p, "   GLITCHES ", 12), p += 12;
	p = utoa(p, u->glitches, 1);
	memcpy(p, "    ", 5);
	fb_text(BTN_X + 30, STAT_Y + 20, 4, u->glitches ? M_YELLOW : WHITE, PANEL, b);
	p = b;
	memcpy(p, "DSP ", 4), p += 4;
	p = utoa(p, u->dsp_lat_us / 1000, 1);
	*p++ = '.';
	p = utoa(p, u->dsp_lat_us / 100 % 10, 1);
	memcpy(p, " MS   ENGINE ", 13), p += 13;
	p = utoa(p, u->eng_ok && !u->bypass ? u->eng_load_pm / 10 : 0, 1);
	memcpy(p, "%   ", 5);
	fb_text(BTN_X + 30, STAT_Y + 80, 4, WHITE, PANEL, b);
	/* Bluetooth: what to do, or what plays */
	static const char *const bts[] = { "BT OFF", "BT: PAIR / CONNECT \"SWEETONE3K\"", "BT: CONNECTED, PLAY MUSIC",
					   "BT: PLAYING " };
	uint32_t st = u->bt_state < 4 ? u->bt_state : 0;
	p = b;
	memcpy(p, bts[st], strlen(bts[st])), p += strlen(bts[st]);
	if (u->bt_pc && st != 1)
		memcpy(p, " +PC", 4), p += 4;
	if (st == 3) {
		p = utoa(p, u->bt_rate / 1000, 1);
		*p++ = '.';
		p = utoa(p, u->bt_rate / 100 % 10, 1);
		memcpy(p, " KHZ", 4), p += 4;
		if (u->trk_drops) {
			memcpy(p, ", DROPS ", 8), p += 8;
			p = utoa(p, u->trk_drops, 1);
		}
	}
	while (p < b + 36)
		*p++ = ' ';
	*p = 0;
	fb_text(BTN_X + 30, STAT_Y + 140, 4, st == 3 ? M_GREEN : st ? WHITE : GREY, PANEL, b);
}

void ui_draw_all(struct ui_shared *u)
{
	fb_fill(0, 0, FB_W, FB_H, BG);
	centered(60, 9, WHITE, BG, "SWEETONE3K", 0, FB_W);
	centered(165, 4, GREY, BG, "NAM GUITAR AMP  -  TONE3000 A2-FULL", 0, FB_W);
	{
		char b[32];
#ifdef UI_HOST
		model_line(u, b, 1);
#else
		model_line(u, b, EXC->kind);
#endif
		draw_model(u, b);
	}
	draw_amp(u);
	fb_text(BTN_X, IN_Y + 12, 6, GREY, BG, "IN");
	fb_text(BTN_X, OUT_Y + 12, 6, GREY, BG, "OUT");
	fb_fill(MET_X, IN_Y, MET_W, MET_H, M_BG);
	fb_fill(MET_X, OUT_Y, MET_W, MET_H, M_BG);
	draw_scale(OUT_Y + MET_H + 6);
	for (unsigned c = 0; c < NCTL; c++)
		draw_ctl(u, c);
	fb_fill(BTN_X, STAT_Y, BTN_W, STAT_H, PANEL);
	status(u);
	draw_stop(0);
	if (!u->touch_ok)
		centered(STOP_Y + STOP_H + 30, 3, GREY, BG, "TOUCH NOT AVAILABLE: STOPS BY ITSELF", 0, FB_W);
}

/* one meter: segments green / yellow above -12 dBFS / red above -3, peak-hold marker */
static void meter(unsigned y, uint32_t pk, unsigned *hold, uint32_t *hold_t, uint32_t now)
{
	unsigned db = db_of(pk);
	unsigned len = db >= DB_RANGE ? 0 : (unsigned)(DB_RANGE - db) * MET_W / DB_RANGE;
	if (len >= *hold || now - *hold_t > 1000) {	/* hold 1 s, then follow */
		*hold = len;
		*hold_t = now;
	}
	const unsigned y12 = (DB_RANGE - 12) * MET_W / DB_RANGE, y3 = (DB_RANGE - 3) * MET_W / DB_RANGE;
	unsigned a = len < y12 ? len : y12;
	fb_fill(MET_X, y, a, MET_H, M_GREEN);
	if (len > y12)
		fb_fill(MET_X + y12, y, (len < y3 ? len : y3) - y12, MET_H, M_YELLOW);
	if (len > y3)
		fb_fill(MET_X + y3, y, len - y3, MET_H, M_RED);
	fb_fill(MET_X + len, y, MET_W - len, MET_H, M_BG);
	if (*hold > len + 6)
		fb_fill(MET_X + *hold - 6, y, 6, MET_H, *hold > y3 ? M_RED : WHITE);
}

void ui_update(struct ui_shared *u, uint32_t now)
{
	meter(IN_Y, u->in_pk, &m.in_hold, &m.in_hold_t, now);
	meter(OUT_Y, u->out_pk, &m.out_hold, &m.out_hold_t, now);
	if (u->limited)
		m.lim_t = now;
	if (u->gate_open)
		m.gate_t = now;
	int lim = now - m.lim_t < 300, gate = u->gate_db != UI_GATE_OFF && now - m.gate_t < 100;
	fb_text(MET_X, LAMP_Y, 4, u->gate_db == UI_GATE_OFF ? BG : gate ? WHITE : GREY, gate ? AMP_ON : BG, " GATE ");
	fb_text(MET_X + MET_W - 7 * 6 * 4, LAMP_Y, 4, lim ? WHITE : GREY, lim ? M_RED : BG, " LIMIT ");
	if ((int)u->bypass != m.bypass_drawn)
		draw_amp(u);
}

#ifndef UI_HOST
static int hit_rect(const struct touch_point *p, unsigned x, unsigned y, unsigned w, unsigned h)
{
	return p->x >= x && p->x < x + w && p->y >= y && p->y < y + h;
}

/* a tap on a control row's - or + button (with a generous margin): step the value, redraw the row */
static int ctl_tap(struct ui_shared *u, const struct touch_point *p)
{
	for (unsigned c = 0; c < NCTL; c++) {
		unsigned y = CTL_Y + c * CTL_H;
		int d = hit_rect(p, BTN_X + 300 - 40, y - 10, CTL_BW + 80, CTL_BH + 20) ? -1 :
			hit_rect(p, BTN_X + BTN_W - CTL_BW - 40, y - 10, CTL_BW + 80, CTL_BH + 20) ? 1 : 0;
		if (!d)
			continue;
		if (c == C_GAIN) {
			int32_t v = u->gain_db + d * UI_GAIN_STEP;
			u->gain_db = v < UI_GAIN_MIN ? UI_GAIN_MIN : v > UI_GAIN_MAX ? UI_GAIN_MAX : v;
		} else if (c == C_VOL) {
			int32_t v = u->vol_db + d * UI_VOL_STEP;
			u->vol_db = v < UI_VOL_MIN ? UI_VOL_MIN : v > UI_VOL_MAX ? UI_VOL_MAX : v;
		} else if (c == C_TRK) {		/* OFF below the lowest level */
			int32_t v = u->trk_db;
			if (v == UI_TRK_OFF)
				v = d > 0 ? UI_TRK_MIN : UI_TRK_OFF;
			else if (v + d * UI_TRK_STEP < UI_TRK_MIN)
				v = UI_TRK_OFF;
			else
				v = v + d * UI_TRK_STEP > UI_TRK_MAX ? UI_TRK_MAX : v + d * UI_TRK_STEP;
			u->trk_db = v;
		} else {				/* OFF below the lowest threshold */
			int32_t v = u->gate_db;
			if (v == UI_GATE_OFF)
				v = d > 0 ? UI_GATE_MIN : UI_GATE_OFF;
			else if (v + d * UI_GATE_STEP < UI_GATE_MIN)
				v = UI_GATE_OFF;
			else
				v = v + d * UI_GATE_STEP > UI_GATE_MAX ? UI_GATE_MAX : v + d * UI_GATE_STEP;
			u->gate_db = v;
		}
		draw_ctl(u, c);
		return 1;
	}
	return 0;
}

/* switch to capture k: stage it for the engine (non-cacheable), then request the load */
static void select_model(struct ui_shared *u, uint32_t k)
{
	u->model_idx = k;
	draw_model(u, "LOADING...");
	memcpy((void *)(ENG_NC_PA + ENG_STAGE_OFF), u->model_data[k], u->model_len[k]);
	EXC->load_len = u->model_len[k];
	dsb();
	m.loading = EXC->load_req + 1;
	EXC->load_req = m.loading;
	dsb();
	u->remote_load = 1;
}

int ui_job(void *arg)
{
	struct ui_shared *u = arg;
	memset(&m, 0, sizeof(m));
	ui_draw_all(u);
	m.n_drawn = u->nmodels, m.seq_drawn = u->remote_seq;
	u->started = 1;
	uint64_t t0 = ticks(), t_met = 0, t_stat = 0;
	int prev = 0;
	while (u->run) {
		uint32_t now = (uint32_t)ms_since(t0);
		if (u->touch_ok) {
			struct touch_point p[TOUCH_MAXP];
			int n = touch_poll(p, TOUCH_MAXP);
			if (n > 0 && prev == 0 && !m.stopping) {	/* a new touch: the first finger decides */
				u->taps++;
				if (hit_rect(&p[0], BTN_X, AMP_Y, BTN_W, AMP_H) && u->eng_ok) {
					u->bypass = !u->bypass;
					draw_amp(u);
				} else if (hit_rect(&p[0], BTN_X, STOP_Y, BTN_W, STOP_H)) {
					m.stopping = 1;
					u->stop_req = 1;
					draw_stop(1);
				} else if (u->nmodels > 1 && !m.loading &&
					   (hit_rect(&p[0], BTN_X, MODEL_Y, SEL_W, MODEL_H) ||
					    hit_rect(&p[0], BTN_X + BTN_W - SEL_W, MODEL_Y, SEL_W, MODEL_H))) {
					int d = p[0].x < BTN_X + BTN_W / 2 ? -1 : 1;
					select_model(u, (u->model_idx + u->nmodels + (uint32_t)d) % u->nmodels);
				} else {
					ctl_tap(u, &p[0]);
				}
			}
			if (n >= 0)
				prev = n;
		}
		if (u->remote_sel && !m.loading && !m.stopping) {	/* the PC asked for a capture */
			uint32_t k = u->remote_sel - 1;
			u->remote_sel = 0;
			if (k < u->nmodels)
				select_model(u, k);
		}
		if (u->nmodels != m.n_drawn && !m.loading) {	/* the PC added a capture */
			char b[32];
			m.n_drawn = u->nmodels;
			model_line(u, b, EXC->kind);
			draw_model(u, b);
		}
		if (u->remote_seq != m.seq_drawn) {	/* the PC changed controls */
			m.seq_drawn = u->remote_seq;
			for (unsigned c = 0; c < NCTL; c++)
				draw_ctl(u, c);
		}
		if (m.loading && EXC->load_done == m.loading) {	/* the engine finished the switch */
			char b[32];
			m.loading = 0;
			u->remote_load = EXC->namb_status == 0 ? 2 : 3;
			if (EXC->namb_status == 0) {
				u->model_loads++;
				model_line(u, b, EXC->kind);
				draw_model(u, b);
			} else {
				memcpy(b, "LOAD FAILED: ", 13);
				utoa(b + 13, EXC->namb_status, 1);
				draw_model(u, b);
			}
		}
		if (now - t_met >= 33) {
			t_met = now;
			ui_update(u, now);
			u->frames++;
		}
		if (now - t_stat >= 250) {
			t_stat = now;
			status(u);
		}
		for (uint64_t w = ticks(); ms_since(w) < 2;)
			;
	}
	u->exited = 1;
	dsb();
	return 0;
}
#endif
