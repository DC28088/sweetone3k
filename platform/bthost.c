/* Bluetooth Classic host: GAP, SSP Just Works, L2CAP, SDP (A2DP Sink record), AVDTP sink (see bthost.h).
 * Protocol facts from the Bluetooth Core, A2DP 1.3 and AVDTP 1.3 specifications. Addresses are kept as HCI has them
 * (least significant byte first) and are never printed unmasked (device identifiers). */
#include "bthost.h"
#include "bt.h"
#include "sys.h"
#include "fb.h"
#include <string.h>

#define MAX_LINKS	2
#define MAX_CH		8
#define MAX_KEYS	8
#define L2_MTU		1024			/* what we accept per L2CAP channel */
#define PSM_SDP		0x0001u
#define PSM_AVDTP	0x0019u
#define SEID		1u

enum { K_NONE, K_SDP, K_SIG, K_MEDIA, K_CTL };
enum { S_IDLE, S_CONFIGURED, S_OPEN, S_STREAMING };

struct link {
	int used;
	uint16_t handle;
	uint8_t addr[6];
	uint8_t rx[4 + L2_MTU + 64];
	unsigned have, need;
	int encrypted;
};

struct chan {
	int used, kind, li;
	uint16_t lcid, rcid, psm, rmtu;
	int cfg_in, cfg_out;			/* their config accepted by us / ours accepted by them */
};

static struct link links[MAX_LINKS];
static struct chan chans[MAX_CH];
static struct { uint8_t addr[6], key[16], type; int used; } keys[MAX_KEYS];
static int newest_key = -1;
static uint16_t next_cid = 0x0040;
static uint8_t sig_id = 1;
static unsigned acl_mtu = 0;
static struct bthost_stats hs;
static bthost_media_fn media_fn;
static struct bthost_sbc_cfg cfg;
static uint8_t codec[4];			/* the SBC information element the source set */
static int sep_state = S_IDLE;
static int sig_ch = -1, media_ch = -1, ctl_ch = -1;
static bthost_ctl_fn ctl_fn;
static uint16_t last_seq;
static int seq_valid;

const struct bthost_stats *bthost_stats(void) { return &hs; }
const struct bthost_sbc_cfg *bthost_config(void) { return &cfg; }
void bthost_on_media(bthost_media_fn fn) { media_fn = fn; }
void bthost_on_ctl(bthost_ctl_fn fn) { ctl_fn = fn; }
int bthost_streaming(void) { return sep_state == S_STREAMING; }
int bthost_connected(void)
{
	for (int i = 0; i < MAX_LINKS; i++)
		if (links[i].used)
			return 1;
	return 0;
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }

static int cmd(uint16_t op, const uint8_t *par, unsigned plen)
{
	uint8_t r[64];
	unsigned n = 0;
	int e = bt_hci_cmd(op, par, plen, r, &n, 1000);
	if (e)
		return e;
	if (r[0] == 0x0e && n >= 6)
		return r[5];				/* Command Complete status */
	if (r[0] == 0x0f && n >= 3)
		return r[2];				/* Command Status status */
	return -1;
}

/* ---------------------------------------------------------------- keys */

static int key_find(const uint8_t *a)
{
	for (int i = 0; i < MAX_KEYS; i++)
		if (keys[i].used && !memcmp(keys[i].addr, a, 6))
			return i;
	return -1;
}

void bthost_add_key(const uint8_t addr[6], const uint8_t key[16], uint8_t type)
{
	int i = key_find(addr);
	for (int j = 0; i < 0 && j < MAX_KEYS; j++)
		if (!keys[j].used)
			i = j;
	if (i < 0)
		i = 0;
	keys[i].used = 1;
	memcpy(keys[i].addr, addr, 6);
	memcpy(keys[i].key, key, 16);
	keys[i].type = type;
	newest_key = i;
}

int bthost_last_key(uint8_t addr[6], uint8_t key[16], uint8_t *type)
{
	if (newest_key < 0)
		return 0;
	memcpy(addr, keys[newest_key].addr, 6);
	memcpy(key, keys[newest_key].key, 16);
	*type = keys[newest_key].type;
	return 1;
}

/* ---------------------------------------------------------------- L2CAP out */

static int link_of_handle(uint16_t h)
{
	for (int i = 0; i < MAX_LINKS; i++)
		if (links[i].used && links[i].handle == h)
			return i;
	return -1;
}

static int l2_send(int li, uint16_t cid, const uint8_t *d, unsigned len)
{
	static uint8_t pdu[4 + L2_MTU + 64];
	if (li < 0 || !links[li].used || len > sizeof(pdu) - 4)
		return -1;
	put16(pdu, len), put16(pdu + 2, cid);
	memcpy(pdu + 4, d, len);
	unsigned total = 4 + len, off = 0, mtu = acl_mtu ? acl_mtu : 27;
	while (off < total) {
		unsigned n = total - off < mtu ? total - off : mtu;
		if (bt_acl_send(links[li].handle, off == 0, pdu + off, n))
			return -1;
		off += n;
	}
	return 0;
}

static void sig_send(int li, uint8_t code, uint8_t id, const uint8_t *d, unsigned len)
{
	uint8_t b[64];
	b[0] = code, b[1] = id;
	put16(b + 2, len);
	memcpy(b + 4, d, len);
	l2_send(li, 0x0001, b, 4 + len);
}

static void send_config_req(int c)
{
	uint8_t d[8];
	put16(d, chans[c].rcid), put16(d + 2, 0);	/* flags: no continuation */
	d[4] = 0x01, d[5] = 2;				/* option MTU */
	put16(d + 6, L2_MTU);
	sig_send(chans[c].li, 0x04, sig_id++, d, 8);
}

static void chan_free(int c)
{
	if (c == sig_ch)
		sig_ch = -1, sep_state = S_IDLE;
	if (c == ctl_ch)
		ctl_ch = -1;
	if (c == media_ch) {
		media_ch = -1;
		if (sep_state > S_CONFIGURED)
			sep_state = S_CONFIGURED;
	}
	chans[c].used = 0;
}

/* ---------------------------------------------------------------- SDP */

/* the A2DP Sink record (attribute ID / value pairs, ascending), handle 0x00010001 */
static const uint8_t rec_a2dp[] = {
	0x09, 0x00, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x01,			/* ServiceRecordHandle */
	0x09, 0x00, 0x01, 0x35, 0x03, 0x19, 0x11, 0x0b,			/* ServiceClassIDList: AudioSink */
	0x09, 0x00, 0x04, 0x35, 0x10,					/* ProtocolDescriptorList */
	0x35, 0x06, 0x19, 0x01, 0x00, 0x09, 0x00, 0x19,			/*   L2CAP, PSM AVDTP */
	0x35, 0x06, 0x19, 0x00, 0x19, 0x09, 0x01, 0x03,			/*   AVDTP 1.3 */
	0x09, 0x00, 0x05, 0x35, 0x03, 0x19, 0x10, 0x02,			/* BrowseGroupList: public browse root */
	0x09, 0x00, 0x09, 0x35, 0x08, 0x35, 0x06, 0x19, 0x11, 0x0d, 0x09, 0x01, 0x03,	/* A2DP 1.3 */
	0x09, 0x01, 0x00, 0x25, 0x0a, 'S', 'W', 'E', 'E', 'T', 'O', 'N', 'E', '3', 'K',	/* ServiceName */
	0x09, 0x03, 0x11, 0x09, 0x00, 0x03,				/* SupportedFeatures: headphone, speaker */
};
static const uint16_t rec_uuids[] = { 0x110b, 0x0100, 0x0019, 0x1002, 0x110d };

/* data element header at p: size of the header and of the data */
static int de_hdr(const uint8_t *p, unsigned avail, unsigned *hl, unsigned *dl)
{
	if (!avail)
		return 0;
	unsigned t = p[0] >> 3, sz = p[0] & 7;
	if (t == 0) {
		*hl = 1, *dl = 0;
		return 1;
	}
	if (sz < 5) {
		*hl = 1, *dl = sz == 0 ? 1u : sz == 1 ? 2u : sz == 2 ? 4u : sz == 3 ? 8u : 16u;
		return 1;
	}
	unsigned k = sz == 5 ? 1u : sz == 6 ? 2u : 4u;
	if (avail < 1 + k)
		return 0;
	*hl = 1 + k;
	*dl = k == 1 ? p[1] : k == 2 ? (unsigned)(p[1] << 8 | p[2]) : (unsigned)(p[3] << 8 | p[4]);
	return 1;
}

/* does every UUID of the search pattern (a DES) belong to our record? */
static int sdp_match(const uint8_t *p, unsigned avail, unsigned *used)
{
	unsigned hl, dl;
	if (!de_hdr(p, avail, &hl, &dl) || (p[0] >> 3) != 6 || hl + dl > avail)
		return -1;
	*used = hl + dl;
	int all = dl > 0;
	for (unsigned o = hl; o < hl + dl;) {
		unsigned h2, d2;
		if (!de_hdr(p + o, hl + dl - o, &h2, &d2) || (p[o] >> 3) != 3)
			return -1;
		uint32_t u;
		const uint8_t *v = p + o + h2;
		if (d2 == 2)
			u = (uint32_t)(v[0] << 8 | v[1]);
		else if (d2 == 4)
			u = (uint32_t)v[0] << 24 | (uint32_t)v[1] << 16 | (uint32_t)v[2] << 8 | v[3];
		else if (d2 == 16) {
			static const uint8_t base[12] = { 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb };
			u = memcmp(v + 4, base, 12) ? 0xffffffffu :
			    (uint32_t)v[0] << 24 | (uint32_t)v[1] << 16 | (uint32_t)v[2] << 8 | v[3];
		} else
			return -1;
		int found = 0;
		for (unsigned i = 0; i < sizeof(rec_uuids) / sizeof(rec_uuids[0]); i++)
			found |= u == rec_uuids[i];
		all &= found;
		o += h2 + d2;
	}
	return all;
}

/* attribute list of our record filtered by an AttributeIDList DES, as a DES (2-byte length) */
static int sdp_attrs(const uint8_t *p, unsigned avail, uint8_t *out, unsigned *olen, unsigned *used)
{
	unsigned hl, dl;
	if (!de_hdr(p, avail, &hl, &dl) || (p[0] >> 3) != 6 || hl + dl > avail)
		return -1;
	*used = hl + dl;
	unsigned n = 3;
	for (unsigned r = 0; r < sizeof(rec_a2dp);) {		/* each attribute: 09 id id, then one element */
		uint16_t id = (uint16_t)(rec_a2dp[r + 1] << 8 | rec_a2dp[r + 2]);
		unsigned h2, d2;
		de_hdr(rec_a2dp + r + 3, sizeof(rec_a2dp) - r - 3, &h2, &d2);
		unsigned alen = 3 + h2 + d2;
		int want = 0;
		for (unsigned o = hl; o < hl + dl;) {
			unsigned h3, d3;
			if (!de_hdr(p + o, hl + dl - o, &h3, &d3))
				return -1;
			const uint8_t *v = p + o + h3;
			if (d3 == 2)
				want |= id == (v[0] << 8 | v[1]);
			else if (d3 == 4)
				want |= id >= (v[0] << 8 | v[1]) && id <= (v[2] << 8 | v[3]);
			o += h3 + d3;
		}
		if (want) {
			memcpy(out + n, rec_a2dp + r, alen);
			n += alen;
		}
		r += alen;
	}
	out[0] = 0x36, out[1] = (uint8_t)((n - 3) >> 8), out[2] = (uint8_t)(n - 3);
	*olen = n;
	return 0;
}

static void sdp_rx(int c, const uint8_t *d, unsigned len)
{
	static uint8_t full[512];			/* the whole answer of the last request, for continuations */
	static unsigned full_len;
	uint8_t rsp[L2_MTU];
	if (len < 5)
		return;
	uint8_t pdu = d[0];
	uint16_t tid = (uint16_t)(d[1] << 8 | d[2]);
	const uint8_t *p = d + 5;
	unsigned plen = len - 5, u = 0, n = 0;
	hs.sdp_requests++;
	if (pdu == 0x02) {				/* ServiceSearchRequest */
		int m = sdp_match(p, plen, &u);
		if (m < 0 || plen < u + 2)
			goto err;
		rsp[5] = 0, rsp[6] = (uint8_t)(m > 0), rsp[7] = 0, rsp[8] = (uint8_t)(m > 0);
		n = 9;
		if (m > 0)
			rsp[n++] = 0x00, rsp[n++] = 0x01, rsp[n++] = 0x00, rsp[n++] = 0x01;
		rsp[n++] = 0;
		rsp[0] = 0x03;
	} else if (pdu == 0x04 || pdu == 0x06) {	/* ServiceAttribute / ServiceSearchAttribute */
		unsigned off = 0, max, a = 0;
		int m = 1;
		if (pdu == 0x04) {
			if (plen < 6)
				goto err;
			m = p[0] == 0 && p[1] == 1 && p[2] == 0 && p[3] == 1;
			u = 4;
		} else if ((m = sdp_match(p, plen, &u)) < 0)
			goto err;
		if (plen < u + 2)
			goto err;
		max = (unsigned)(p[u] << 8 | p[u + 1]);
		u += 2;
		uint8_t lst[256];
		unsigned ll = 0;
		if (sdp_attrs(p + u, plen - u, lst, &ll, &a))
			goto err;
		u += a;
		if (u < plen && p[u] == 2 && u + 2 < plen)	/* continuation state: our 2-byte offset */
			off = (unsigned)(p[u + 1] << 8 | p[u + 2]);
		else {
			if (pdu == 0x06) {
				if (m > 0) {
					full[0] = 0x35, full[1] = (uint8_t)ll;
					memcpy(full + 2, lst, ll);
					full_len = 2 + ll;
				} else
					full[0] = 0x35, full[1] = 0, full_len = 2;
			} else {
				if (!m) {
					rsp[0] = 0x01, rsp[5] = 0x00, rsp[6] = 0x02;	/* invalid record handle */
					n = 7;
					goto send;
				}
				memcpy(full, lst, ll);
				full_len = ll;
			}
		}
		if (max < 7)
			max = 7;
		if (max > sizeof(rsp) - 16)
			max = sizeof(rsp) - 16;
		unsigned chunk = full_len - off < max ? full_len - off : max;
		rsp[0] = pdu == 0x04 ? 0x05 : 0x07;
		rsp[5] = (uint8_t)(chunk >> 8), rsp[6] = (uint8_t)chunk;
		memcpy(rsp + 7, full + off, chunk);
		n = 7 + chunk;
		if (off + chunk < full_len) {
			rsp[n++] = 2;
			rsp[n++] = (uint8_t)((off + chunk) >> 8), rsp[n++] = (uint8_t)(off + chunk);
		} else
			rsp[n++] = 0;
	} else {
err:
		rsp[0] = 0x01, rsp[5] = 0x00, rsp[6] = 0x03;	/* invalid request syntax */
		n = 7;
	}
send:
	rsp[1] = (uint8_t)(tid >> 8), rsp[2] = (uint8_t)tid;
	rsp[3] = (uint8_t)((n - 5) >> 8), rsp[4] = (uint8_t)(n - 5);
	l2_send(chans[c].li, chans[c].rcid, rsp, n);
}

/* ---------------------------------------------------------------- AVDTP */

static const unsigned rates[4] = { 16000, 32000, 44100, 48000 };

static void parse_codec(const uint8_t *e)
{
	memcpy(codec, e, 4);
	unsigned f = e[0] >> 4, m = e[0] & 15, bl = e[1] >> 4, sb = (e[1] >> 2) & 3, al = e[1] & 3;
	cfg.rate = f & 8 ? 16000 : f & 4 ? 32000 : f & 2 ? 44100 : 48000;
	cfg.mode = m & 8 ? 0 : m & 4 ? 1 : m & 2 ? 2 : 3;	/* mono, dual, stereo, joint */
	cfg.channels = cfg.mode ? 2 : 1;
	cfg.blocks = bl & 8 ? 4 : bl & 4 ? 8 : bl & 2 ? 12 : 16;
	cfg.subbands = sb & 2 ? 4 : 8;
	cfg.alloc = al & 2 ? 1 : 0;				/* 1 SNR, 0 loudness */
	cfg.min_bitpool = e[2], cfg.max_bitpool = e[3];
	(void)rates;
}

static void avdtp_reply(int c, uint8_t label, uint8_t type, uint8_t sigid, const uint8_t *p, unsigned n)
{
	uint8_t b[32];
	b[0] = (uint8_t)(label << 4 | type), b[1] = sigid;
	memcpy(b + 2, p, n);
	l2_send(chans[c].li, chans[c].rcid, b, 2 + n);
}

static void avdtp_rx(int c, const uint8_t *d, unsigned len)
{
	static const uint8_t caps[] = { 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x3f, 0xff, 2, 53 };
	if (len < 2)
		return;
	uint8_t label = d[0] >> 4, type = d[0] & 3, sigid = d[1] & 0x3f;
	if (type != 0)					/* responses to us: we send no commands */
		return;
	hs.avdtp_cmds++;
	uint8_t acp = len > 2 ? d[2] >> 2 : 0;
	uint8_t e[2];
	switch (sigid) {
	case 0x01: {					/* DISCOVER */
		uint8_t r[2] = { (uint8_t)(SEID << 2 | (sep_state != S_IDLE) << 1), 0x08 };	/* audio, sink */
		avdtp_reply(c, label, 2, sigid, r, 2);
		return;
	}
	case 0x02: case 0x0c:				/* GET_(ALL_)CAPABILITIES */
		if (acp != SEID)
			break;
		avdtp_reply(c, label, 2, sigid, caps, sizeof(caps));
		return;
	case 0x03: case 0x05: {				/* SET_CONFIGURATION, RECONFIGURE */
		if (acp != SEID)
			break;
		unsigned o = sigid == 0x03 ? 4 : 3;
		int ok = 0;
		while (o + 2 <= len) {
			uint8_t cat = d[o], losc = d[o + 1];
			if (o + 2 + losc > len)
				break;
			if (cat == 0x07 && losc >= 6 && d[o + 2] >> 4 == 0 && d[o + 3] == 0)
				parse_codec(d + o + 4), ok = 1;
			o += 2 + losc;
		}
		if (!ok && sigid == 0x03) {
			e[0] = 0x07, e[1] = 0x29;		/* media codec: unsupported configuration */
			avdtp_reply(c, label, 3, sigid, e, 2);
			hs.avdtp_rejects++;
			return;
		}
		if (sigid == 0x03)
			sep_state = S_CONFIGURED;
		BT_LOG("BT AVDTP %s: SBC %u HZ, %u CH (MODE %u), %u BLOCKS, %u SUBBANDS, %s, BITPOOL %u-%u\n",
			sigid == 0x03 ? "SET CONFIGURATION" : "RECONFIGURE", cfg.rate, cfg.channels, cfg.mode, cfg.blocks,
			cfg.subbands, cfg.alloc ? "SNR" : "LOUDNESS", cfg.min_bitpool, cfg.max_bitpool);
		avdtp_reply(c, label, 2, sigid, 0, 0);
		return;
	}
	case 0x04: {					/* GET_CONFIGURATION */
		uint8_t r[10] = { 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, codec[0], codec[1], codec[2], codec[3] };
		avdtp_reply(c, label, 2, sigid, r, 10);
		return;
	}
	case 0x06:					/* OPEN: the media channel follows */
		sep_state = S_OPEN;
		avdtp_reply(c, label, 2, sigid, 0, 0);
		return;
	case 0x07:					/* START */
		sep_state = S_STREAMING, hs.starts++, seq_valid = 0;
		BT_LOG("BT AVDTP START\n");
		avdtp_reply(c, label, 2, sigid, 0, 0);
		return;
	case 0x09:					/* SUSPEND */
		sep_state = S_OPEN, hs.suspends++;
		BT_LOG("BT AVDTP SUSPEND\n");
		avdtp_reply(c, label, 2, sigid, 0, 0);
		return;
	case 0x08: case 0x0a:				/* CLOSE, ABORT */
		sep_state = S_IDLE;
		BT_LOG("BT AVDTP %s\n", sigid == 0x08 ? "CLOSE" : "ABORT");
		avdtp_reply(c, label, 2, sigid, 0, 0);
		return;
	case 0x0d:					/* DELAY_REPORT */
		avdtp_reply(c, label, 2, sigid, 0, 0);
		return;
	default:
		avdtp_reply(c, label, 1, sigid, 0, 0);	/* general reject */
		hs.avdtp_rejects++;
		return;
	}
	e[0] = 0x12;					/* BAD_ACP_SEID */
	avdtp_reply(c, label, 3, sigid, e, 1);
	hs.avdtp_rejects++;
}

static void media_rx(const uint8_t *d, unsigned len)
{
	if (len < 13 || (d[0] >> 6) != 2) {
		hs.media_bad++;
		return;
	}
	unsigned o = 12 + 4u * (d[0] & 15);
	if (d[0] & 0x10) {				/* header extension */
		if (o + 4 > len) {
			hs.media_bad++;
			return;
		}
		o += 4 + 4u * (unsigned)(d[o + 2] << 8 | d[o + 3]);	/* big-endian length in 32-bit words */
	}
	if (o + 1 > len) {
		hs.media_bad++;
		return;
	}
	uint16_t seq = (uint16_t)(d[2] << 8 | d[3]);
	uint32_t ts = (uint32_t)d[4] << 24 | (uint32_t)d[5] << 16 | (uint32_t)d[6] << 8 | d[7];
	if (seq_valid && (uint16_t)(seq - last_seq) != 1)
		hs.media_lost += (uint16_t)(seq - last_seq - 1);
	last_seq = seq, seq_valid = 1, hs.last_seq = seq;
	unsigned frames = d[o] & 15;
	hs.media_pkts++, hs.media_frames += frames, hs.media_bytes += len - o - 1;
	if (media_fn && sep_state == S_STREAMING)
		media_fn(d + o + 1, len - o - 1, frames, ts);
}

/* ---------------------------------------------------------------- L2CAP in */

static int chan_by_lcid(int li, uint16_t cid)
{
	for (int c = 0; c < MAX_CH; c++)
		if (chans[c].used && chans[c].li == li && chans[c].lcid == cid)
			return c;
	return -1;
}

static void sig_rx(int li, const uint8_t *d, unsigned len)
{
	for (unsigned o = 0; o + 4 <= len;) {
		uint8_t code = d[o], id = d[o + 1];
		unsigned cl = le16(d + o + 2);
		const uint8_t *p = d + o + 4;
		if (o + 4 + cl > len)
			break;
		uint8_t r[16];
		switch (code) {
		case 0x02: {				/* Connection Request: psm, scid */
			uint16_t psm = le16(p), scid = le16(p + 2);
			int c = -1, kind = psm == PSM_SDP ? K_SDP : psm == PSM_AVDTP ? (sig_ch < 0 ? K_SIG : K_MEDIA) :
				psm == BTHOST_PSM_CTL ? K_CTL : K_NONE;
			if (kind == K_CTL && (!links[li].encrypted || ctl_ch >= 0)) {
				put16(r, 0), put16(r + 2, scid);
				put16(r + 4, ctl_ch >= 0 ? 0x0004 : 0x0003), put16(r + 6, 0);	/* no resources / security block */
				sig_send(li, 0x03, id, r, 8);
				hs.ctl_refused++;
				break;
			}
			for (int i = 0; kind != K_NONE && i < MAX_CH && c < 0; i++)
				if (!chans[i].used)
					c = i;
			put16(r + 2, scid), put16(r + 6, 0);
			if (c < 0 || (kind == K_MEDIA && (sep_state != S_OPEN || media_ch >= 0))) {
				put16(r, 0), put16(r + 4, kind == K_NONE ? 0x0002 : 0x0004);	/* PSM not supported / no resources */
				sig_send(li, 0x03, id, r, 8);
				break;
			}
			memset(&chans[c], 0, sizeof(chans[c]));
			chans[c].used = 1, chans[c].kind = kind, chans[c].li = li, chans[c].psm = psm;
			chans[c].lcid = next_cid++, chans[c].rcid = scid, chans[c].rmtu = 672;
			if (kind == K_SIG)
				sig_ch = c;
			else if (kind == K_MEDIA)
				media_ch = c;
			else if (kind == K_CTL)
				ctl_ch = c, hs.ctl_opens++;
			put16(r, chans[c].lcid), put16(r + 4, 0);
			sig_send(li, 0x03, id, r, 8);
			send_config_req(c);
			hs.l2cap_open++;
			BT_LOG("BT L2CAP: %s CHANNEL OPEN (PSM %x)\n", kind == K_SDP ? "SDP" : kind == K_SIG ? "AVDTP SIGNALING" :
				kind == K_CTL ? "CONTROL" : "AVDTP MEDIA", psm);
			break;
		}
		case 0x04: {				/* Configuration Request: dcid, flags, options */
			int c = chan_by_lcid(li, le16(p));
			if (c < 0) {
				put16(r, 0x0002), put16(r + 2, le16(p)), put16(r + 4, 0);	/* invalid CID */
				sig_send(li, 0x01, id, r, 6);
				break;
			}
			for (unsigned q = 4; q + 2 <= cl; q += 2u + p[q + 1])
				if ((p[q] & 0x7f) == 0x01 && p[q + 1] == 2)
					chans[c].rmtu = le16(p + q + 2);
			put16(r, chans[c].rcid), put16(r + 2, 0), put16(r + 4, 0);	/* success, no options */
			sig_send(li, 0x05, id, r, 6);
			chans[c].cfg_in = 1;
			break;
		}
		case 0x05: {				/* Configuration Response: scid, flags, result */
			int c = chan_by_lcid(li, le16(p));
			if (c >= 0 && cl >= 6 && le16(p + 4) == 0)
				chans[c].cfg_out = 1;
			break;
		}
		case 0x06: {				/* Disconnection Request: dcid, scid */
			int c = chan_by_lcid(li, le16(p));
			put16(r, le16(p)), put16(r + 2, le16(p + 2));
			sig_send(li, 0x07, id, r, 4);
			if (c >= 0)
				chan_free(c);
			break;
		}
		case 0x08:				/* Echo Request */
			sig_send(li, 0x09, id, 0, 0);
			break;
		case 0x0a: {				/* Information Request */
			uint16_t t = le16(p);
			put16(r, t);
			if (t == 0x0002) {		/* extended features: fixed channels */
				put16(r + 2, 0), r[4] = 0x80, r[5] = r[6] = r[7] = 0;
				sig_send(li, 0x0b, id, r, 8);
			} else if (t == 0x0003) {	/* fixed channels: signaling only */
				put16(r + 2, 0);
				memset(r + 4, 0, 8), r[4] = 0x02;
				sig_send(li, 0x0b, id, r, 12);
			} else {
				put16(r + 2, 1);	/* not supported */
				sig_send(li, 0x0b, id, r, 4);
			}
			break;
		}
		case 0x01: case 0x03: case 0x07: case 0x09: case 0x0b:
			break;				/* responses / rejects to our requests */
		default:
			put16(r, 0);			/* command not understood */
			sig_send(li, 0x01, id, r, 2);
			break;
		}
		o += 4 + cl;
	}
}

static void l2_rx(int li, const uint8_t *d, unsigned len)
{
	uint16_t cid = le16(d + 2);
	const uint8_t *p = d + 4;
	unsigned n = len - 4;
	if (cid == 0x0001) {
		sig_rx(li, p, n);
		return;
	}
	int c = chan_by_lcid(li, cid);
	if (c < 0)
		return;
	if (chans[c].kind == K_SDP)
		sdp_rx(c, p, n);
	else if (chans[c].kind == K_SIG)
		avdtp_rx(c, p, n);
	else if (chans[c].kind == K_MEDIA)
		media_rx(p, n);
	else if (chans[c].kind == K_CTL) {
		hs.ctl_rx++;
		if (ctl_fn)
			ctl_fn(p, n);
	}
}

static void acl_rx(const uint8_t *pkt, unsigned n)
{
	uint16_t hf = le16(pkt);
	unsigned len = le16(pkt + 2), pb = (hf >> 12) & 3;
	int li = link_of_handle(hf & 0x0fff);
	if (li < 0)
		return;
	struct link *l = &links[li];
	const uint8_t *d = pkt + 4;
	if (len + 4 > n)
		return;
	if (pb == 2 || pb == 0) {			/* start of an L2CAP PDU */
		l->have = 0;
		if (len < 4)
			return;
		l->need = 4u + le16(d);
		if (l->need > sizeof(l->rx)) {
			l->need = 0;
			return;
		}
	} else if (!l->need)
		return;
	if (l->have + len > sizeof(l->rx)) {
		l->need = 0;
		return;
	}
	memcpy(l->rx + l->have, d, len);
	l->have += len;
	if (l->have >= l->need) {
		l2_rx(li, l->rx, l->need);
		l->need = 0, l->have = 0;
	}
}

/* ---------------------------------------------------------------- HCI events */

static void event(const uint8_t *e, unsigned n)
{
	uint8_t code = e[0];
	const uint8_t *p = e + 2;
	uint8_t r[32];
	switch (code) {
	case 0x04:					/* Connection Request: addr, class, link type */
		memcpy(r, p, 6);
		if (p[9] == 0x01) {
			r[6] = 0x01;			/* stay peripheral (no role switch) */
			cmd(0x0409, r, 7);
		} else {
			r[6] = 0x0d;			/* SCO/eSCO: limited resources */
			cmd(0x040a, r, 7);
		}
		break;
	case 0x03:					/* Connection Complete: status, handle, addr, type, encryption */
		if (p[0] == 0 && p[9] == 0x01) {
			for (int i = 0; i < MAX_LINKS; i++)
				if (!links[i].used) {
					memset(&links[i], 0, sizeof(links[i]));
					links[i].used = 1, links[i].handle = le16(p + 1) & 0x0fff;
					memcpy(links[i].addr, p + 3, 6);
					break;
				}
			hs.connections++;
			BT_LOG("BT CONNECTED: HANDLE %x (DEVICE XX:XX:XX:XX:XX:XX)\n", le16(p + 1));
		} else
			BT_LOG("BT CONNECTION FAILED: STATUS %x\n", p[0]);
		break;
	case 0x05: {					/* Disconnection Complete: status, handle, reason */
		int li = link_of_handle(le16(p + 1) & 0x0fff);
		if (li >= 0) {
			for (int c = 0; c < MAX_CH; c++)
				if (chans[c].used && chans[c].li == li)
					chan_free(c);
			links[li].used = 0;
		}
		hs.disconnections++;
		BT_LOG("BT DISCONNECTED: HANDLE %x REASON %x\n", le16(p + 1), p[3]);
		break;
	}
	case 0x17: {					/* Link Key Request */
		int k = key_find(p);
		memcpy(r, p, 6);
		if (k >= 0) {
			memcpy(r + 6, keys[k].key, 16);
			cmd(0x040b, r, 22);
			hs.keys_given++;
		} else {
			cmd(0x040c, r, 6);
			hs.keys_missing++;
		}
		break;
	}
	case 0x18:					/* Link Key Notification: addr, key, type */
		bthost_add_key(p, p + 6, p[22]);
		hs.pairings++;
		BT_LOG("BT PAIRED: LINK KEY TYPE %u STORED (RAM ONLY)\n", p[22]);
		break;
	case 0x16:					/* PIN Code Request (legacy pairing): 0000 */
		memcpy(r, p, 6), r[6] = 4;
		memset(r + 7, 0, 16), memcpy(r + 7, "0000", 4);
		cmd(0x040d, r, 23);
		break;
	case 0x31:					/* IO Capability Request */
		memcpy(r, p, 6);
		r[6] = 0x03, r[7] = 0x00, r[8] = 0x04;	/* NoInputNoOutput, no OOB, general bonding without MITM */
		cmd(0x042b, r, 9);
		break;
	case 0x33:					/* User Confirmation Request: Just Works, accept */
		memcpy(r, p, 6);
		cmd(0x042c, r, 6);
		break;
	case 0x34:					/* User Passkey Request: we cannot type */
		memcpy(r, p, 6);
		cmd(0x042f, r, 6);
		break;
	case 0x36:					/* Simple Pairing Complete */
		if (p[0])
			hs.pair_fail++;
		BT_LOG("BT SIMPLE PAIRING COMPLETE: STATUS %x\n", p[0]);
		break;
	case 0x06:
		BT_LOG("BT AUTHENTICATION COMPLETE: STATUS %x\n", p[0]);
		break;
	case 0x08: {					/* Encryption Change: status, handle, enabled */
		int li = link_of_handle(le16(p + 1) & 0x0fff);
		if (li >= 0)
			links[li].encrypted = p[0] == 0 && p[3] != 0;
		BT_LOG("BT ENCRYPTION %s: STATUS %x\n", p[3] ? "ON" : "OFF", p[0]);
		break;
	}
	case 0x12:
		BT_LOG("BT ROLE CHANGE: STATUS %x, NOW %s\n", p[0], p[7] ? "PERIPHERAL" : "CENTRAL");
		break;
	default:
		break;
	}
	(void)n;
}

void bthost_poll(void)
{
	static uint8_t buf[4 + 1100];
	int n;
	for (int k = 0; k < 8 && (n = bt_event(buf, sizeof(buf))) > 0; k++)
		event(buf, (unsigned)n);
	for (int k = 0; k < 16 && (n = bt_acl_recv(buf)) > 0; k++)
		acl_rx(buf, (unsigned)n);
}

int bthost_init(const char *name)
{
	uint8_t p[248];
	unsigned credits = 0;
	int e = bt_acl_config(&acl_mtu, &credits);
	BT_LOG("BT ACL: RC %d, %u BYTES X %u BUFFERS\n", e, acl_mtu, credits);
	if (e)
		return -1;
	static const uint8_t mask[8] = { 0xff, 0xff, 0xfb, 0xff, 0x07, 0xf8, 0xbf, 0x3d };
	int r1 = cmd(0x0c01, mask, 8);				/* Set_Event_Mask */
	memset(p, 0, sizeof(p));
	unsigned nl = (unsigned)strlen(name);
	memcpy(p, name, nl);
	int r2 = cmd(0x0c13, p, 248);				/* Write_Local_Name */
	static const uint8_t cod[3] = { 0x14, 0x04, 0x24 };	/* rendering + audio, audio/video loudspeaker */
	int r3 = cmd(0x0c24, cod, 3);				/* Write_Class_Of_Device */
	uint8_t one = 1;
	int r4 = cmd(0x0c56, &one, 1);				/* Write_Simple_Pairing_Mode */
	uint8_t pol[2] = { 0x05, 0x00 };			/* role switch + sniff allowed */
	int r5 = cmd(0x080f, pol, 2);				/* Write_Default_Link_Policy_Settings */
	uint8_t eir[241];					/* FEC not required, then the EIR data */
	memset(eir, 0, sizeof(eir));
	eir[0] = 0;
	eir[1] = (uint8_t)(nl + 1), eir[2] = 0x09;		/* complete local name */
	memcpy(eir + 3, name, nl);
	unsigned o = 3 + nl;
	eir[o++] = 3, eir[o++] = 0x03, eir[o++] = 0x0b, eir[o++] = 0x11;	/* 16-bit UUIDs: audio sink */
	int r6 = cmd(0x0c52, eir, 241);				/* Write_Extended_Inquiry_Response */
	uint8_t scan = 0x03;
	int r7 = cmd(0x0c1a, &scan, 1);				/* Write_Scan_Enable: inquiry + page */
	BT_LOG("BT HOST: EVENT MASK %d NAME %d CLASS %d SSP %d POLICY %d EIR %d SCAN %d\n", r1, r2, r3, r4, r5, r6, r7);
	return r1 || r2 || r3 || r4 || r7 ? -2 : 0;
}

int bthost_ctl_open(void) { return ctl_ch >= 0 && chans[ctl_ch].cfg_in && chans[ctl_ch].cfg_out; }

unsigned bthost_ctl_mtu(void)
{
	unsigned m = ctl_ch >= 0 ? chans[ctl_ch].rmtu : 0;
	return m > L2_MTU ? L2_MTU : m;
}

int bthost_ctl_send(const uint8_t *msg, unsigned len)
{
	if (!bthost_ctl_open() || len > bthost_ctl_mtu())
		return -1;
	hs.ctl_tx++;
	return l2_send(chans[ctl_ch].li, chans[ctl_ch].rcid, msg, len);
}

/* drop every link (the source sees a clean disconnection, not a timeout) and stop being discoverable */
void bthost_shutdown(void)
{
	uint8_t scan = 0, r[3];
	cmd(0x0c1a, &scan, 1);
	for (int i = 0; i < MAX_LINKS; i++)
		if (links[i].used) {
			put16(r, links[i].handle), r[2] = 0x13;	/* remote user terminated connection */
			cmd(0x0406, r, 3);
		}
	for (uint64_t t = ticks(); bthost_connected() && ms_since(t) < 1000;)
		bthost_poll();
}
