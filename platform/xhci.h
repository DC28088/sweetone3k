#pragma once
#include <stdint.h>

/*
 * Minimal polled xHCI host for the DWC3 at 0x0a600000 (one device on the root port, no hubs, no interrupts).
 * MMU off or Device-mapped; DMA buffers are static and physically addressed (the USB SID runs in SMMU stage-1
 * bypass, qcom,smmu-s1-bypass in the stock DT).
 */

struct xhci_result {
	int stage;			/* last stage reached, see xhci.c (XS_*) */
	int err;			/* 0 or a negative code from the stage that failed */
	uint32_t gsnpsid, gctl_before;
	uint16_t hciversion;
	uint32_t hcs1, hcs2, hcc1, pagesize, nscratch;
	uint32_t usb2_port, usb2_count, usb3_port, usb3_count;	/* from the supported-protocol capabilities */
	uint32_t portsc_run, portsc_conn, portsc_reset;		/* root port: after run, at connect, after reset */
	uint32_t connect_ms, reset_ms;
	int speed;			/* PORTSC speed: 1 FS, 2 LS, 3 HS, 4 SS */
	int slot;
	uint32_t cc_enable, cc_address, cc_eval;	/* command completion codes */
	uint32_t cc_dev8, cc_dev18, cc_cfg9, cc_cfg;	/* transfer completion codes */
	uint32_t ep0_errors, ep0_last_cc, cc_reset_ep, cc_set_deq;
	uint32_t utmi_cfg_found, utmi_cfg_set, guctl, gfladj;	/* frame clock: mock-UTMI RCG before/after, DWC3 regs */
	int utmi_rc;	/* EP0 halts recovered (also after the probe) */
	uint8_t dev[18];
	uint16_t cfg_len;
	uint8_t cfg[512];
};

/* still_ok() is called while waiting; returning 0 aborts (e.g. the sink detached or VBUS was switched off). */
int xhci_probe(struct xhci_result *r, int (*still_ok)(void));
void xhci_stop(void);		/* halt the host controller (before handing the DWC3 back to device mode) */

/* After a successful probe: SET_CONFIGURATION 1, Configure Endpoint (isoch IN), SET_INTERFACE, SET_CUR rate, then
 * 32 isoch TDs queued, one per 1 ms frame (explicit Frame IDs). Poll often (the ring holds 32 ms). */
struct xhci_audio {
	uint8_t iface, alt, ep, interval;
	uint16_t mps, avg_len;
	uint32_t rate, rate_read;
	uint32_t cc_setcfg, cc_cfgep, cc_setif, cc_setcur, cc_getcur;
	uint8_t fu_id;			/* feature unit to read (mute, volume) before streaming; 0 = skip */
	uint8_t mute;
	int16_t vol;
	uint32_t cc_mute, cc_vol;
};
int xhci_audio_start(struct xhci_audio *a);
unsigned xhci_audio_poll(void (*on_packet)(const uint8_t *p, unsigned len, unsigned cc));
uint32_t xhci_mfindex(void);	/* 125 us microframe counter (14 bits), 0 when not running */
void xhci_audio_stats(unsigned *resyncs, unsigned *missed);	/* schedule restarts, missed-service TDs */
int xhci_control_in(uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint8_t *out, uint16_t len);

/* Frame-clock test (see xhci.c): microframes per second as found, with the mock-UTMI clock at 19.2 MHz, and with
 * GUCTL/GFLADJ set for a 60 MHz reference. Leaves the controller halted in host mode (usbnet_restart afterwards). */
struct xhci_clk {
	uint32_t guctl0, gfladj0, gctl0, utmi_cmd0, utmi_cfg0, utmi_cbcr0;
	int rc[3], rcg_rc, rcg_back_rc;
	uint32_t uframes_per_s[3], guctl[3], gfladj[3], utmi_cfg[3];
	uint32_t guctl_end, gfladj_end, utmi_cfg_end;
};
int xhci_clock_test(struct xhci_clk *c);
