#pragma once
#include <stdint.h>

/*
 * USB-C source role + VBUS for a USB device (the AB13X) on the PM6150 SMB5 charger, as a pollable module (the
 * same register sequence as usbdiag's VBUS step, OBSERVED working in usbvbus/usbhost runs). Needs a build with
 * SPMI_ALLOW_OTG (platform/spmi.c then allows writes to exactly 0x1140, 0x1152, 0x1153 and 0x1544).
 *
 * otg_begin: only while no VBUS comes from outside; OTG off, OTG current limit 500 mA, OTG enable under software
 *            control, Type-C mode source only.
 * otg_poll:  VBUS on once a sink (Rd) is attached; off at once on detach, on an OTG fault bit (DCDC_RT bits 0-2),
 *            on VBUS from outside, or after max_on_ms. Call every few ms (an SPMI read takes 1-13 ms).
 * otg_end:   VBUS off and ABL's four values written back (read-back checked).
 */
enum { OTG_IDLE, OTG_WAIT_SINK, OTG_ON, OTG_OFF };

struct otg {
	int state, restored, rc_begin;
	uint8_t abl_ilim, abl_otgcfg, abl_mode, abl_fsw;
	uint8_t misc, src, dcdc, usbin;		/* last reads */
	uint64_t t_begin, t_on, t_off;		/* ticks */
	const char *why_off;
	uint32_t polls, max_poll_us, read_errors;
};

int otg_vbus_in(void);				/* 1 if VBUS is present (USBIN_RT bit 4), -1 on a read error */
int otg_begin(struct otg *o);			/* 0 = waiting for a sink */
int otg_poll(struct otg *o, unsigned max_on_ms);	/* returns o->state */
void otg_off(struct otg *o, const char *why);	/* VBUS off now (state OTG_OFF) */
int otg_end(struct otg *o);			/* 0 = ABL values back */
void otg_emergency(void);			/* from app_emergency(): VBUS off, mode back, no checks */
