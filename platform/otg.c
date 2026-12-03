/* USB-C source role + VBUS on the PM6150 SMB5 (see otg.h). */
#include "otg.h"
#include "spmi.h"
#include "sys.h"

#define R_DCDC_RT	0x1110		/* bits 0-2: otg-fail, otg-oc-disable-sw, otg-oc-hiccup */
#define R_OTG_CMD	0x1140		/* bit 0 OTG_EN */
#define R_FSW		0x1150		/* DCDC_FSW_SEL: the boost's switching frequency (smb5-reg.h) */
#define OTG_FSW		0x0b		/* Linux smb5 OTG value ("800 kHz"); the bootloader leaves 0x08, which puts ~24 dB
					 * of hiss into the AB13X's input (noise run 2, 2026-12-03) */
#define R_OTG_ILIM	0x1152		/* 500 mA + 500 mA x code (PM8150B table) */
#define R_OTG_CFG	0x1153		/* bit 1 OTG_EN_SRC_CFG: 1 = Type-C hardware, 0 = software */
#define R_USBIN_RT	0x1310		/* bit 4 VBUS present */
#define R_SRC_STS	0x1508		/* we are the source: bits 2-3 Rd seen */
#define R_MISC_STS	0x150b		/* bit 0 CC attached, bit 6 we are the source */
#define R_MODE		0x1544		/* 2 sink only, 4 source only */

static volatile int touched;
static uint8_t mode_saved, fsw_saved;

static int rd(struct otg *o, unsigned a, uint8_t *v)
{
	int r = spmi_read(0, a, v);
	if (r) {
		if (o)
			o->read_errors++;
		*v = 0xee;
	}
	return r;
}

static int wr(unsigned a, uint8_t v)
{
	uint8_t back = 0;
	if (spmi_write(0, a, v) || spmi_read(0, a, &back) || back != v)
		return -1;
	return 0;
}

int otg_vbus_in(void)
{
	uint8_t v;
	if (rd(0, R_USBIN_RT, &v))
		return -1;
	return (v >> 4) & 1;
}

int otg_begin(struct otg *o)
{
	o->state = OTG_IDLE, o->why_off = 0, o->restored = 0;
	o->polls = o->max_poll_us = o->read_errors = 0;
	o->t_begin = ticks(), o->t_on = o->t_off = 0;
	if (otg_vbus_in() != 0)
		return o->rc_begin = -1;		/* VBUS from outside (PC still in) or no answer */
	if (rd(o, R_OTG_ILIM, &o->abl_ilim) || rd(o, R_OTG_CFG, &o->abl_otgcfg) || rd(o, R_MODE, &o->abl_mode) ||
	    rd(o, R_FSW, &o->abl_fsw))
		return o->rc_begin = -2;
	mode_saved = o->abl_mode, fsw_saved = o->abl_fsw;
	touched = 1;
	if (wr(R_OTG_CMD, 0) || wr(R_OTG_ILIM, 0) || wr(R_OTG_CFG, o->abl_otgcfg & ~2u) || wr(R_FSW, OTG_FSW) ||
	    wr(R_MODE, 4)) {
		otg_end(o);
		return o->rc_begin = -3;
	}
	o->state = OTG_WAIT_SINK;
	return o->rc_begin = 0;
}

void otg_off(struct otg *o, const char *why)
{
	spmi_write(0, R_OTG_CMD, 0);
	if (o->state == OTG_ON || o->state == OTG_WAIT_SINK) {
		o->state = OTG_OFF;
		o->t_off = ticks();
		o->why_off = why;
	}
}

int otg_poll(struct otg *o, unsigned max_on_ms)
{
	if (o->state != OTG_WAIT_SINK && o->state != OTG_ON)
		return o->state;
	uint64_t t0 = ticks();
	rd(o, R_MISC_STS, &o->misc);
	rd(o, R_SRC_STS, &o->src);
	rd(o, R_DCDC_RT, &o->dcdc);
	int sink = (o->misc & 1) && (o->misc & 0x40) && (o->src & 0x0c) && o->misc != 0xee;
	if (o->state == OTG_ON) {
		const char *why = !sink ? "SINK DETACHED" : (o->dcdc & 7) ? "OTG FAULT BIT" :
			ms_since(o->t_on) >= max_on_ms ? "TIME LIMIT" : 0;
		if (why)
			otg_off(o, why);
	} else {
		rd(o, R_USBIN_RT, &o->usbin);
		if (o->usbin != 0xee && (o->usbin & 0x10))
			otg_off(o, "VBUS FROM OUTSIDE BEFORE ANY SINK");
		else if (sink && spmi_write(0, R_OTG_CMD, 1) == 0) {
			o->state = OTG_ON;
			o->t_on = ticks();
		}
	}
	o->polls++;
	uint32_t us = (uint32_t)((ticks() - t0) * 1000000 / tick_hz());
	if (us > o->max_poll_us)
		o->max_poll_us = us;
	return o->state;
}

int otg_end(struct otg *o)
{
	int e = 0;
	e |= wr(R_OTG_CMD, 0);
	if (o->state == OTG_ON || o->state == OTG_WAIT_SINK)
		otg_off(o, "END");
	e |= wr(R_MODE, o->abl_mode);
	e |= wr(R_OTG_CFG, o->abl_otgcfg);
	e |= wr(R_OTG_ILIM, o->abl_ilim);
	e |= wr(R_FSW, o->abl_fsw);
	o->restored = !e;
	if (!e)
		touched = 0;
	return e ? -1 : 0;
}

void otg_emergency(void)
{
	if (touched) {
		spmi_write(0, R_OTG_CMD, 0);
		spmi_write(0, R_MODE, mode_saved);
		spmi_write(0, R_FSW, fsw_saved);
	}
}
