/*
 * Live log over USB: the phone as a USB Ethernet device (CDC-ECM), polled, sending the console log as UDP
 * datagrams to 192.168.7.1:5140 (tools/usblog.py on the PC). Also answers ARP and ping for 192.168.7.2.
 *
 * Controller sequence after ios-sweet's sweet_usb.c (OBSERVED enumerating at high speed on sweet): ABL leaves the
 * DWC3 (0x0a600000) powered, clocked, in device mode and halted, with the QUSB2 PHY set up. We soft-reset the
 * device controller, give it an event buffer in our memory, configure endpoint 0, force the VBUS session in the
 * Qualcomm wrapper (QSCRATCH) and run. Control transfers follow Linux drivers/usb/dwc3 ep0.c. The DMA area is
 * cleaned/invalidated around every transfer (no IO coherency), which is also correct with the MMU off.
 * MAC addresses, IPs and the NetworkManager profile match ios-sweet's, so the PC side is already set up.
 */
#include "usbnet.h"
#include "fb.h"
#include "sys.h"
#include <string.h>

#define GCC_USB30_PRIM_GDSCR	0x0010f004UL
#define DWC			0x0a600000UL
#define QSCRATCH		0x0a6f8800UL
#define GCTL			0xc110
#define GEVNTADRLO		0xc400
#define GEVNTADRHI		0xc404
#define GEVNTSIZ		0xc408
#define GEVNTCOUNT		0xc40c
#define DCFG			0xc700
#define DCTL			0xc704
#define DEVTEN			0xc708
#define DSTS			0xc70c
#define DALEPENA		0xc720
#define DEPCMDPAR2(n)		(0xc800 + 0x10 * (n))
#define DEPCMDPAR1(n)		(0xc804 + 0x10 * (n))
#define DEPCMDPAR0(n)		(0xc808 + 0x10 * (n))
#define DEPCMD(n)		(0xc80c + 0x10 * (n))
#define DCTL_RUN_STOP		(1u << 31)
#define DCTL_CSFTRST		(1u << 30)
#define DSTS_DEVCTRLHLT		(1u << 22)
#define DEPCMD_SETEPCONFIG	1
#define DEPCMD_SETTRANSFRESOURCE 2
#define DEPCMD_SETSTALL		4
#define DEPCMD_STARTTRANSFER	6
#define DEPCMD_ENDTRANSFER	8
#define DEPCMD_HIPRI_FORCERM	(1u << 11)
#define DEPCMD_DEPSTARTCFG	9
#define DEPCMD_CMDACT		(1u << 10)
#define TRB_HWO			(1u << 0)
#define TRB_LST			(1u << 1)
#define TRB_ISP_IMI		(1u << 10)
#define TRB_IOC			(1u << 11)
#define TRBCTL_NORMAL		(1u << 4)
#define TRBCTL_SETUP		(2u << 4)
#define TRBCTL_STATUS2		(3u << 4)
#define TRBCTL_STATUS3		(4u << 4)
#define TRBCTL_DATA		(5u << 4)

/* DMA area */
#define D_EVT		0x0000
#define D_EVT_SIZE	0x1000
#define D_TRB_OUT	0x1000
#define D_TRB_IN	0x1010
#define D_TRB_RX	0x1020
#define D_TRB_TX	0x1030
#define D_SETUP		0x1040
#define D_TRB_INT	0x1050
#define D_DATA		0x1100
#define D_NOTIFY	0x1300
#define D_RX		0x2000
#define D_TX		0x2800
#define FRAME_MAX	0x800
#define EP_RX		2	/* 0x01 bulk OUT */
#define EP_TX		3	/* 0x81 bulk IN */
#define EP_INT		5	/* 0x82 interrupt IN */

static uint8_t dma[0x4000] __attribute__((aligned(4096)));

static struct {
	int started, in_poll, configured, data_alt, tx_busy, host_seen, reboot_req;
	enum { EP0_SETUP, EP0_DATA, EP0_WAIT_STATUS2, EP0_WAIT_STATUS3, EP0_STATUS } state;
	int data_in;
	uint32_t evt_pos;
	uint8_t resource[6];
	uint8_t host_mac[6];
	uint16_t ip_id;
	uint64_t log_sent, log_acked;	/* log_sent: queued up to here; log_acked: the PC took it up to here */
	int tx_is_log;
	struct usbnet_stats st;
} u;

static const uint8_t my_mac[6] = { 0x02, 0x00, 0x5e, 0x77, 0xee, 0x02 };
static const uint8_t my_ip[4] = { 192, 168, 7, 2 }, host_ip[4] = { 192, 168, 7, 1 };

static inline uint32_t drd(uint32_t off) { return rd32(DWC + off); }
static inline void dwr(uint32_t off, uint32_t v) { wr32(DWC + off, v); dsb(); }
static inline uint64_t dpa(uint32_t off) { return (uint64_t)dma + off; }

static void dsync(uint32_t off, uint32_t len)
{
	for (uint64_t a = dpa(off) & ~63UL; a < dpa(off) + len; a += 64)
		__asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
	dsb();
}

static int epcmd(unsigned ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	dwr(DEPCMDPAR0(ep), p0);
	dwr(DEPCMDPAR1(ep), p1);
	dwr(DEPCMDPAR2(ep), p2);
	dwr(DEPCMD(ep), cmd | DEPCMD_CMDACT);
	for (int i = 0; i < 100000; i++) {
		uint32_t v = drd(DEPCMD(ep));
		if (!(v & DEPCMD_CMDACT)) {
			if ((v >> 12) & 0xf)
				return -1;
			if (ep > 1 && ep < 6 && (cmd & 0xf) == DEPCMD_STARTTRANSFER)
				u.resource[ep] = (uint8_t)((v >> 16) & 0x7f);
			return 0;
		}
	}
	return -2;
}

static void start_trb(unsigned ep, uint32_t trb, uint32_t buf, uint32_t len, uint32_t ctl)
{
	volatile uint32_t *t = (volatile uint32_t *)(dma + trb);
	uint64_t b = dpa(buf);
	t[0] = (uint32_t)b;
	t[1] = (uint32_t)(b >> 32);
	t[2] = len;
	t[3] = ctl | TRB_HWO | TRB_LST | TRB_ISP_IMI | TRB_IOC;
	dsync(trb, 16);
	if (len)
		dsync(buf, len);
	uint64_t tp = dpa(trb);
	epcmd(ep, DEPCMD_STARTTRANSFER, (uint32_t)(tp >> 32), (uint32_t)tp, 0);
}

static void ep0_start(unsigned ep, uint32_t buf, uint32_t len, uint32_t ctl)
{
	start_trb(ep, ep ? D_TRB_IN : D_TRB_OUT, buf, len, ctl);
}

static void start_setup(void)
{
	u.state = EP0_SETUP;
	ep0_start(0, D_SETUP, 8, TRBCTL_SETUP);
}

/* ---- descriptors: CDC-ECM, VID 0x1209 PID 0x0001 (pid.codes test ID), as ios-sweet ---- */

static const uint8_t dev_desc[18] = {
	18, 1, 0x00, 0x02, 0x02, 0x00, 0x00, 64, 0x09, 0x12, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1,
};
static const uint8_t cfg_desc[80] = {
	9, 2, 80, 0, 2, 1, 0, 0x80, 250,
	9, 4, 0, 0, 1, 0x02, 0x06, 0x00, 0,
	5, 0x24, 0x00, 0x10, 0x01,
	5, 0x24, 0x06, 0, 1,
	13, 0x24, 0x0f, 4, 0, 0, 0, 0, 0xea, 0x05, 0, 0, 0,
	7, 5, 0x82, 0x03, 16, 0, 9,
	9, 4, 1, 0, 0, 0x0a, 0x00, 0x00, 0,
	9, 4, 1, 1, 2, 0x0a, 0x00, 0x00, 0,
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,
	7, 5, 0x01, 0x02, 0x00, 0x02, 0,
};

static uint32_t string_desc(unsigned idx, uint8_t *out)
{
	const char *s;
	switch (idx) {
	case 0:
		out[0] = 4, out[1] = 3, out[2] = 0x09, out[3] = 0x04;
		return 4;
	case 1: s = "SweetOne3K"; break;
	case 2: s = "SweetOne3K log (USB Ethernet)"; break;
	case 3: s = "0001"; break;
	case 4: s = "02005E77EE01"; break;	/* the host side's MAC (ECM iMACAddress) */
	default: return 0;
	}
	uint32_t n = 2;
	for (; *s && n < 126; s++)
		out[n++] = (uint8_t)*s, out[n++] = 0;
	out[0] = (uint8_t)n;
	out[1] = 3;
	return n;
}

/* ---- data endpoints ---- */

static void rx_arm(void) { start_trb(EP_RX, D_TRB_RX, D_RX, FRAME_MAX, TRBCTL_NORMAL); }

static void notify_connected(void)
{
	uint8_t *n = dma + D_NOTIFY;
	n[0] = 0xa1, n[1] = 0x00, n[2] = 1, n[3] = 0, n[4] = 0, n[5] = 0, n[6] = 0, n[7] = 0;
	start_trb(EP_INT, D_TRB_INT, D_NOTIFY, 8, TRBCTL_NORMAL);
}

static void reset_data(void)
{
	u.configured = 0;
	u.data_alt = 0;
	u.tx_busy = 0;
	/* a log datagram still in flight at a reset (PC unplugged and replugged) was lost: send it again */
	u.log_sent = u.log_acked;
	u.tx_is_log = 0;
	const unsigned eps[3] = { EP_RX, EP_TX, EP_INT };
	for (unsigned i = 0; i < 3; i++) {
		unsigned ep = eps[i];
		if (u.resource[ep]) {
			epcmd(ep, DEPCMD_ENDTRANSFER | DEPCMD_HIPRI_FORCERM | ((uint32_t)u.resource[ep] << 16), 0, 0, 0);
			delay_ms(1);
			u.resource[ep] = 0;
		}
	}
	dwr(DALEPENA, drd(DALEPENA) & ~((1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT)));
}

static int configure(void)
{
	if (u.configured)
		return 0;
	if (epcmd(0, DEPCMD_DEPSTARTCFG | (2u << 16), 0, 0, 0) ||
	    epcmd(EP_RX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3), (1u << 8) | ((uint32_t)EP_RX << 25), 0) ||
	    epcmd(EP_RX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    epcmd(EP_TX, DEPCMD_SETEPCONFIG, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | ((uint32_t)EP_TX << 25), 0) ||
	    epcmd(EP_TX, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    epcmd(EP_INT, DEPCMD_SETEPCONFIG, (3u << 1) | (16u << 3) | (2u << 17),
		  (1u << 8) | (8u << 16) | ((uint32_t)EP_INT << 25), 0) ||
	    epcmd(EP_INT, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0)) {
		u.st.errors++;
		return -1;
	}
	dwr(DALEPENA, drd(DALEPENA) | (1u << EP_RX) | (1u << EP_TX) | (1u << EP_INT));
	u.configured = 1;
	rx_arm();
	return 0;
}

static void setup(void)
{
	const uint8_t *s = dma + D_SETUP;
	uint8_t *data = dma + D_DATA;
	uint8_t type = s[0], req = s[1];
	uint16_t value = (uint16_t)(s[2] | s[3] << 8), index = (uint16_t)(s[4] | s[5] << 8),
		 length = (uint16_t)(s[6] | s[7] << 8);
	uint32_t n = 0;
	int ok = 1;
	u.data_in = (type & 0x80) != 0;
	if ((type & 0x60) == 0x20) {
		ok = length == 0;	/* class requests (SET_ETHERNET_PACKET_FILTER) */
	} else if (type & 0x60) {
		ok = 0;
	} else if (req == 6) {
		switch (value >> 8) {
		case 1: memcpy(data, dev_desc, sizeof(dev_desc)); n = sizeof(dev_desc); break;
		case 2: memcpy(data, cfg_desc, sizeof(cfg_desc)); n = sizeof(cfg_desc); break;
		case 3: n = string_desc(value & 0xff, data); ok = n != 0; break;
		default: ok = 0; break;
		}
	} else if (req == 5) {
		dwr(DCFG, (drd(DCFG) & ~(0x7fu << 3)) | ((uint32_t)(value & 0x7f) << 3));
	} else if (req == 9) {
		if (value == 1)
			ok = configure() == 0;
		else if (value == 0)
			reset_data();
		else
			ok = 0;
	} else if (req == 8) {
		data[0] = (uint8_t)u.configured;
		n = 1;
	} else if (req == 0) {
		data[0] = 0, data[1] = 0;
		n = 2;
	} else if (req == 11) {
		if (index == 1) {
			if (value > 1) {
				ok = 0;
			} else {
				u.data_alt = value;
				if (value == 1 && u.configured)
					notify_connected();
			}
		}
	} else if (req == 10) {
		data[0] = index == 1 ? (uint8_t)u.data_alt : 0;
		n = 1;
	} else if (req != 1 && req != 3) {
		ok = 0;
	}
	if (!ok) {
		epcmd(0, DEPCMD_SETSTALL, 0, 0, 0);
		start_setup();
		return;
	}
	if (length == 0) {
		u.state = EP0_WAIT_STATUS2;
		return;
	}
	u.state = EP0_DATA;
	if (u.data_in)
		ep0_start(1, D_DATA, n > length ? length : n, TRBCTL_DATA);
	else
		ep0_start(0, D_DATA, 64, TRBCTL_DATA);
}

/* ---- tiny IPv4: ARP, ICMP echo, UDP out ---- */

static uint16_t csum(const uint8_t *p, uint32_t n)
{
	uint32_t s = 0;
	for (uint32_t i = 0; i + 1 < n; i += 2)
		s += (uint32_t)(p[i] << 8 | p[i + 1]);
	if (n & 1)
		s += (uint32_t)p[n - 1] << 8;
	while (s >> 16)
		s = (s & 0xffff) + (s >> 16);
	return (uint16_t)~s;
}

static void send_frame(uint32_t len)
{
	if ((len % 512) == 0)
		dma[D_TX + len++] = 0;	/* avoid needing a zero-length packet */
	u.tx_busy = 1;
	u.st.tx_frames++;
	start_trb(EP_TX, D_TRB_TX, D_TX, len, TRBCTL_NORMAL);
}

static int ip_eq(const uint8_t *a, const uint8_t *b) { return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3]; }

static void rx_frame(const uint8_t *f, uint32_t len)
{
	if (len < 14)
		return;
	uint16_t et = (uint16_t)(f[12] << 8 | f[13]);
	if (et == 0x0806 && len >= 42) {	/* ARP */
		const uint8_t *a = f + 14;
		if (a[7] == 1 && ip_eq(a + 24, my_ip)) {
			memcpy(u.host_mac, a + 8, 6);
			u.host_seen = 1;
			if (u.tx_busy)
				return;
			uint8_t *o = dma + D_TX;
			memcpy(o, a + 8, 6);
			memcpy(o + 6, my_mac, 6);
			o[12] = 0x08, o[13] = 0x06;
			uint8_t *r = o + 14;
			r[0] = 0, r[1] = 1, r[2] = 8, r[3] = 0, r[4] = 6, r[5] = 4, r[6] = 0, r[7] = 2;
			memcpy(r + 8, my_mac, 6);
			memcpy(r + 14, my_ip, 4);
			memcpy(r + 18, a + 8, 10);	/* target = requester MAC + IP */
			send_frame(42);
		}
		return;
	}
	if (et != 0x0800 || len < 34)
		return;
	const uint8_t *ip = f + 14;
	uint32_t ihl = (ip[0] & 0xf) * 4u, tot = (uint32_t)(ip[2] << 8 | ip[3]);
	if (ihl < 20 || tot > len - 14 || !ip_eq(ip + 16, my_ip))
		return;
	if (ip_eq(ip + 12, host_ip)) {
		memcpy(u.host_mac, f + 6, 6);
		u.host_seen = 1;
	}
	if (ip[9] == 17 && tot >= ihl + 8 + 15) {	/* UDP command to port 5141 */
		const uint8_t *ud = ip + ihl;
		static const char cmd[] = "reboot-fastboot";
		if (ud[2] == 0x14 && ud[3] == 0x15 && !memcmp(ud + 8, cmd, sizeof(cmd) - 1))
			u.reboot_req = 1;
	}
	if (ip[9] == 1 && tot >= ihl + 8 && ip[ihl] == 8 && !u.tx_busy) {	/* ping */
		uint8_t *o = dma + D_TX;
		memcpy(o, f, 14 + tot);
		memcpy(o, f + 6, 6);
		memcpy(o + 6, my_mac, 6);
		uint8_t *oi = o + 14;
		memcpy(oi + 12, my_ip, 4);
		memcpy(oi + 16, ip + 12, 4);
		oi[10] = oi[11] = 0;
		uint16_t c = csum(oi, ihl);
		oi[10] = (uint8_t)(c >> 8), oi[11] = (uint8_t)c;
		uint8_t *ic = oi + ihl;
		ic[0] = 0;
		ic[2] = ic[3] = 0;
		c = csum(ic, tot - ihl);
		ic[2] = (uint8_t)(c >> 8), ic[3] = (uint8_t)c;
		send_frame(14 + tot);
	}
}

static void rx_done(void)
{
	volatile uint32_t *t = (volatile uint32_t *)(dma + D_TRB_RX);
	dsync(D_TRB_RX, 16);
	uint32_t len = FRAME_MAX - (t[2] & 0xffffff);
	dsync(D_RX, FRAME_MAX);
	u.st.rx_frames++;
	if (len <= 1518)
		rx_frame(dma + D_RX, len);
	rx_arm();
}

/* One UDP datagram with the next log bytes, if the link is ready and the IN endpoint is idle. */
static void log_pump(void)
{
	if (!u.configured || u.data_alt != 1 || u.tx_busy || !u.host_seen)
		return;
	static uint8_t chunk[1400];
	uint32_t n = log_read(&u.log_sent, (char *)chunk, sizeof(chunk));
	if (!n)
		return;
	uint8_t *o = dma + D_TX;
	memcpy(o, u.host_mac, 6);
	memcpy(o + 6, my_mac, 6);
	o[12] = 0x08, o[13] = 0x00;
	uint8_t *ip = o + 14;
	uint32_t tot = 20 + 8 + n;
	ip[0] = 0x45, ip[1] = 0, ip[2] = (uint8_t)(tot >> 8), ip[3] = (uint8_t)tot;
	u.ip_id++;
	ip[4] = (uint8_t)(u.ip_id >> 8), ip[5] = (uint8_t)u.ip_id, ip[6] = 0x40, ip[7] = 0;
	ip[8] = 64, ip[9] = 17, ip[10] = 0, ip[11] = 0;
	memcpy(ip + 12, my_ip, 4);
	memcpy(ip + 16, host_ip, 4);
	uint16_t c = csum(ip, 20);
	ip[10] = (uint8_t)(c >> 8), ip[11] = (uint8_t)c;
	uint8_t *ud = ip + 20;
	ud[0] = 0x14, ud[1] = 0x14, ud[2] = 0x14, ud[3] = 0x14;	/* 5140 -> 5140 */
	ud[4] = (uint8_t)((8 + n) >> 8), ud[5] = (uint8_t)(8 + n), ud[6] = 0, ud[7] = 0;
	memcpy(ud + 8, chunk, n);
	u.st.log_bytes += n;
	send_frame(14 + tot);
	u.tx_is_log = 1;
}

/* ---- events ---- */

static void event(uint32_t ev)
{
	u.st.events++;
	if (ev & 1) {
		uint32_t type = (ev >> 8) & 0xf;
		if (type == 1) {		/* USB reset */
			reset_data();
			u.host_seen = 0;	/* wait for the PC's probe again: its interface is not up yet after a replug */
			dwr(DCFG, drd(DCFG) & ~(0x7fu << 3));
			u.st.resets++;
		} else if (type == 2) {		/* connect done */
			epcmd(0, DEPCMD_SETEPCONFIG, (64u << 3) | (2u << 30), (1u << 8) | (1u << 10), 0);
			epcmd(1, DEPCMD_SETEPCONFIG, (64u << 3) | (2u << 30), (1u << 8) | (1u << 10) | (1u << 25), 0);
			u.st.speed = drd(DSTS) & 7;
			u.st.connects++;
		} else if (type == 0) {
			reset_data();
			u.host_seen = 0;
		}
		return;
	}
	unsigned ep = (ev >> 1) & 0x1f, type = (ev >> 6) & 0xf, status = (ev >> 12) & 0xf;
	if (ep == EP_RX && type == 1) {
		u.resource[EP_RX] = 0;
		if (u.configured)
			rx_done();
		return;
	}
	if (ep == EP_TX && type == 1) {
		u.resource[EP_TX] = 0;
		u.tx_busy = 0;
		if (u.tx_is_log)
			u.log_acked = u.log_sent;
		u.tx_is_log = 0;
		return;
	}
	if (ep == EP_INT && type == 1)
		u.resource[EP_INT] = 0;
	if (ep > 1)
		return;
	if (type == 1) {
		if (u.state == EP0_SETUP) {
			dsync(D_SETUP, 8);
			setup();
		} else if (u.state == EP0_DATA) {
			u.state = EP0_WAIT_STATUS3;
		} else if (u.state == EP0_STATUS) {
			start_setup();
		}
	} else if (type == 3 && status == 2 && (u.state == EP0_WAIT_STATUS2 || u.state == EP0_WAIT_STATUS3)) {
		uint32_t ctl = u.state == EP0_WAIT_STATUS3 ? TRBCTL_STATUS3 : TRBCTL_STATUS2;
		u.state = EP0_STATUS;
		ep0_start(ep, D_DATA, 0, ctl);
	}
}

void usbnet_poll(void)
{
	if (!u.started || u.in_poll)
		return;
	u.in_poll = 1;
	uint32_t count = drd(GEVNTCOUNT) & 0xffff;
	if (count) {
		dsync(D_EVT, D_EVT_SIZE);
		for (uint32_t done = 0; done < count; done += 4) {
			uint32_t ev = *(volatile uint32_t *)(dma + D_EVT + u.evt_pos);
			u.evt_pos = (u.evt_pos + 4) % D_EVT_SIZE;
			event(ev);
		}
		dwr(GEVNTCOUNT, count);
	}
	log_pump();
	u.in_poll = 0;
}

int usbnet_start(void)
{
	if (!(rd32(GCC_USB30_PRIM_GDSCR) & (1u << 31)))
		return -1;	/* USB power domain off: touching the DWC3 would hang */
	if ((drd(0xc120) & 0xffff0000u) != 0x55330000u)
		return -2;	/* GSNPSID: not a DWC3 */
	memset(dma, 0, sizeof(dma));
	dsync(0, sizeof(dma));
	dwr(DCTL, DCTL_CSFTRST);
	uint64_t t0 = ticks();
	while ((drd(DCTL) & DCTL_CSFTRST) && ms_since(t0) < 500)
		;
	if (drd(DCTL) & DCTL_CSFTRST)
		return -3;
	dwr(GEVNTADRLO, (uint32_t)dpa(D_EVT));
	dwr(GEVNTADRHI, (uint32_t)(dpa(D_EVT) >> 32));
	dwr(GEVNTSIZ, (1u << 31) | D_EVT_SIZE);	/* interrupt masked: polled */
	dwr(GEVNTCOUNT, drd(GEVNTCOUNT) & 0xffff);
	u.evt_pos = 0;
	dwr(DCFG, drd(DCFG) & ~(7u | (0x7fu << 3)));	/* high speed, address 0 */
	dwr(DEVTEN, 0x7);				/* disconnect, reset, connect done */
	if (epcmd(0, DEPCMD_DEPSTARTCFG, 0, 0, 0) ||
	    epcmd(0, DEPCMD_SETEPCONFIG, 512u << 3, (1u << 8) | (1u << 10), 0) ||
	    epcmd(0, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0) ||
	    epcmd(1, DEPCMD_SETEPCONFIG, 512u << 3, (1u << 8) | (1u << 10) | (1u << 25), 0) ||
	    epcmd(1, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0))
		return -4;
	dwr(DALEPENA, 0x3);
	start_setup();
	wr32(QSCRATCH + 0x10, rd32(QSCRATCH + 0x10) | (1u << 20) | (1u << 28));	/* VBUS valid, SW session */
	wr32(QSCRATCH + 0x30, rd32(QSCRATCH + 0x30) | (1u << 24));		/* LANE0_PWR_PRESENT */
	dsb();
	dwr(DCTL, drd(DCTL) | DCTL_RUN_STOP);
	t0 = ticks();
	while ((drd(DSTS) & DSTS_DEVCTRLHLT) && ms_since(t0) < 500)
		;
	u.started = 1;
	return (drd(DSTS) & DSTS_DEVCTRLHLT) ? -5 : 0;
}

int usbnet_reboot_requested(void) { return u.reboot_req; }
/* Hand the controller to someone else (host mode): halt the device controller; usbnet_poll does nothing after. */
void usbnet_stop(void)
{
	if (!u.started)
		return;
	dwr(DCTL, drd(DCTL) & ~DCTL_RUN_STOP);
	uint64_t t0 = ticks();
	while (!(drd(DSTS) & DSTS_DEVCTRLHLT) && ms_since(t0) < 500)
		;
	u.started = 0;
}

/* Device mode again after someone else used the controller: the log continues from the last datagram the PC took. */
int usbnet_restart(void)
{
	u.started = 0;
	u.configured = 0;
	u.data_alt = 0;
	u.tx_busy = 0;
	u.host_seen = 0;
	u.tx_is_log = 0;
	u.log_sent = u.log_acked;
	u.state = EP0_SETUP;
	for (unsigned i = 0; i < sizeof(u.resource); i++)
		u.resource[i] = 0;
	dwr(GCTL, (drd(GCTL) & ~(3u << 12)) | (2u << 12));	/* PRTCAPDIR = device */
	return usbnet_start();
}

int usbnet_ready(void) { return u.started && u.configured && u.data_alt == 1 && u.host_seen; }
const struct usbnet_stats *usbnet_stats(void) { return &u.st; }

/* Send everything logged so far, for up to ms (e.g. before halting or a risky step). */
void usbnet_flush(unsigned ms)
{
	uint64_t t0 = ticks();
	while (usbnet_ready() && log_pending(u.log_sent) && ms_since(t0) < ms)
		usbnet_poll();
}
