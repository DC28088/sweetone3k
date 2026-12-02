/* FastRPC root + sensors PD listener for the ADSP, bare metal (see fastrpc.h). */
#include <string.h>
#include "fastrpc.h"
#include "sensorfs.h"
#include "fb.h"

#define SC_MAKE(m, in, out)	((((uint32_t)(m) & 0x1f) << 24) | (((in) & 0xff) << 16) | (((out) & 0xff) << 8))
#define SC_METHOD(sc)		(((sc) >> 24) & 0x1f)
#define SC_IN(sc)		(((sc) >> 16) & 0xff)
#define SC_OUT(sc)		(((sc) >> 8) & 0xff)
#define SC_HANDLES(sc)		((((sc) >> 4) & 0xf) + ((sc) & 0xf))

#define PD_ROOT		0
#define PD_SENSORS	2	/* downstream FASTRPC_INIT_ATTACH_SENSORS */
#define H_PROCESS_GROUP	1
#define H_REMOTECTL	0
#define H_LISTENER	3
#define BALIGN		128
#define M_FDLIST	16
#define M_CRCLIST	64
#define MAXARGS		16
#define BUFS_LEN	0x10000u	/* next2 in-buffer: the DSP's packed in bufs + out lens */
#define OBUF_MAX	0x20000u	/* our packed out bufs */
#define TGID		0x5331		/* our "process" id (any nonzero; ios-sweet used getpid()) */

#define AEE_EFAILED	1
#define AEE_EBADPARM	14
#define AEE_EUNSUPPORTED 20

/* reverse handles handed out by apps_remotectl open (guess, ios-sweet: any nonzero value works) */
#define RH_APPS_STD	0x11
#define RH_APPS_MEM	0x12
#define RH_MSGD		0x13

struct smq_msg {
	uint32_t pid, tid;
	uint64_t ctx;
	uint32_t handle, sc;
	uint64_t addr, size;
};
struct rarg {
	void *p;
	uint32_t len;
};

static fastrpc_send_fn tx;
static uint8_t *dma_cpu;
static uint64_t dsp_base;
static uint32_t seq;
static int verb;
static uint8_t meta[0x2000];

struct sess {
	const char *name;
	uint32_t pd, client, size, ctxn, ctxbase;
	uint8_t *cpu;
	uint64_t dsp;
	int state;
	uint64_t cur_ctx;
	uint32_t cur_sc, out_off[MAXARGS];
	struct rarg cur[MAXARGS];
	uint32_t listener_h;
	uint32_t n2_in[4], n2_out[4];
	uint8_t n2_bufs[BUFS_LEN] __attribute__((aligned(8))), obuf[OBUF_MAX] __attribute__((aligned(8)));
	uint32_t obuf_len, prev_ctx, calls;
	int prev_result, n2_retry;
};
static struct sess s_root = { .name = "ROOT PD", .pd = PD_ROOT, .ctxbase = 0, .prev_result = -1 },
		   s_sns = { .name = "SENSORS PD", .pd = PD_SENSORS, .ctxbase = 127, .prev_result = -1 };

static uint32_t n_std[40], n_ctl, n_other, n_err, n_dropped;
static const char *std_name[] = { "fopen", "freopen", "fflush", "fclose", "fread", "fwrite", "fgetpos", "fsetpos",
	"ftell", "fseek", "flen", "rewind", "feof", "ferror", "clearerr", "print_string", "getenv", "setenv",
	"unsetenv", "fopen_with_env", "fgets", "get_search_paths_with_env", "fileExists", "fsync", "fremove",
	"fdopen_decrypt", "opendir", "closedir", "readdir", "mkdir", "rmdir", "stat", "ftrunc", "frename",
	"fopen_fd", "fclose_fd", "fopen_with_env_fd" };
#define NSTDNAME (sizeof(std_name) / sizeof(std_name[0]))

static uint32_t align(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

/* The MMU is off: all RAM is Device memory, so byte-wise copies cost ~50-100 ns per byte. 64 KB per reverse call
 * stalled the audio loop for tens of ms (passthru run 2); copy 8 bytes at a time where both sides allow it. */
static void dcopy(void *d, const void *s, uint32_t n)
{
	uint8_t *dp = d;
	const uint8_t *sp = s;
	if (!(((uintptr_t)dp | (uintptr_t)sp) & 7)) {
		for (; n >= 8; n -= 8, dp += 8, sp += 8)
			*(volatile uint64_t *)dp = *(const volatile uint64_t *)sp;
	}
	while (n--)
		*dp++ = *sp++;
}

/* ---- forward invoke: metadata + copies of all buffers in the session's half of the DMA buffer ---- */
static int invoke(struct sess *s, uint32_t handle, uint32_t sc, struct rarg *a)
{
	uint32_t n = SC_IN(sc) + SC_OUT(sc);
	if (n > MAXARGS)
		return -1;
	uint32_t metalen = n * (16 + 8 + 16) + 8 * M_FDLIST + 4 * M_CRCLIST, off = metalen;
	if (metalen > sizeof(meta))
		return -1;
	memset(meta, 0, metalen);
	uint8_t *rpra = meta, *list = meta + 16 * n, *pages = list + 8 * n;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t pg[2] = { a[i].len ? 1u : 0u, i };
		memcpy(list + 8 * i, pg, 8);
		uint64_t pv = 0, len = a[i].len, pp[2] = { 0, 0 };
		if (a[i].len) {
			off = align(off, BALIGN);
			if (off + a[i].len > s->size)
				return -1;
			pv = s->dsp + off;
			pp[0] = pv & ~0xfffull;
			pp[1] = (((pv + len - 1) >> 12) - (pv >> 12) + 1) << 12;
			if (i < SC_IN(sc))
				dcopy(s->cpu + off, a[i].p, a[i].len);	/* out buffers: the DSP fills them, no zeroing */
			s->out_off[i] = off;
			off += a[i].len;
		}
		uint64_t r[2] = { pv, len };
		memcpy(rpra + 16 * i, r, 16);
		memcpy(pages + 16 * i, pp, 16);
	}
	dcopy(s->cpu, meta, metalen);
#ifdef __aarch64__
	__asm__ volatile("dsb sy" ::: "memory");	/* buffer complete before the DSP is told */
#endif
	seq++;
	s->ctxn = s->ctxn % 127 + 1;
	s->cur_ctx = (uint64_t)(s->ctxbase + s->ctxn) << 4 | s->pd;	/* root 1..127, sensors 128..254 */
	s->cur_sc = sc;
	if (n)
		memcpy(s->cur, a, n * sizeof(*a));
	/* pid 0 for the kernel-originated attach (downstream), the client otherwise */
	struct smq_msg m = { s->state == 1 ? 0 : s->client, s->client, s->cur_ctx, handle, sc, s->dsp,
			     align(off, 4096) };
	if (verb && s->state != 5)
		kprintf("RPC: %s -> H %u M %u IN %u OUT %u CTX %lx\n", s->name, handle, SC_METHOD(sc), SC_IN(sc), SC_OUT(sc),
			(unsigned long)m.ctx);
	return tx(&m, sizeof(m)) ? -1 : 0;
}

static void fetch_outs(struct sess *s)
{
	uint32_t first = SC_IN(s->cur_sc), end = first + SC_OUT(s->cur_sc);
	for (uint32_t i = first; i < end; i++) {
		uint32_t len = s->cur[i].len;
		/* next2: of the 64 KB in-buffer only the bytes the DSP packed (n2_out[3], fetched just before) */
		if (s->state == 5 && s->cur[i].p == s->n2_bufs && s->n2_out[3] < len)
			len = s->n2_out[3];
		if (len)
			dcopy(s->cur[i].p, s->cpu + s->out_off[i], len);
	}
}

/* ---- apps_std ---- */
static uint32_t g32(const struct rarg *a, uint32_t o)
{
	uint32_t v = 0;
	if (a->len >= o + 4)
		memcpy(&v, (uint8_t *)a->p + o, 4);
	return v;
}

static void p32(struct rarg *a, uint32_t o, uint32_t v)
{
	if (a->len >= o + 4)
		memcpy((uint8_t *)a->p + o, &v, 4);
}

static const char *str(const struct rarg *a)
{
	if (!a->len || ((char *)a->p)[a->len - 1])
		return NULL;
	return a->p;
}

static const char lib_path[] = "/vendor/lib/rfsa/adsp;/vendor/dsp/sensorspd;/vendor/dsp;/usr/lib/qcom/adsp;/dsp";

static int env(const char *name, const char **val)
{
	if (!strcmp(name, "ADSP_LIBRARY_PATH")) {
		*val = lib_path;
		return 0;
	}
	return -1;
}

static int cat3(char *o, size_t cap, const char *a, size_t la, const char *b)
{
	size_t lb = strlen(b);
	if (la + 1 + lb + 1 > cap)
		return -1;
	memcpy(o, a, la);
	o[la] = '/';
	memcpy(o + la + 1, b, lb + 1);
	return 0;
}

static int apps_std(uint32_t sc, struct rarg *a, const char **what)
{
	uint32_t mid = SC_METHOD(sc), nin = SC_IN(sc), nout = SC_OUT(sc);
	struct rarg *p0 = &a[0];
	int r = 0;
	*what = "";
	if (mid == 31) {	/* extended: the method id is primIn word 0 */
		if (nin < 1 || p0->len < 4)
			return AEE_EBADPARM;
		mid = g32(p0, 0);
	}
	if (mid < 40)
		n_std[mid]++;
	switch (mid) {
	case 0: {	/* fopen: in {nameLen, modeLen} name mode, out {fd} */
		const char *n = nin == 3 ? str(&a[1]) : NULL, *m = nin == 3 ? str(&a[2]) : NULL;
		uint32_t fd = 0;
		if (!n || !m || nout != 1)
			return AEE_EBADPARM;
		*what = n;
		r = sfs_open(n, m, &fd);
		if (!r)
			p32(&a[3], 0, fd);
		break;
	}
	case 19: {	/* fopen_with_env: in {4 lens} env delim name mode, out {fd} */
		const char *e = nin == 5 ? str(&a[1]) : NULL, *d = nin == 5 ? str(&a[2]) : NULL;
		const char *n = nin == 5 ? str(&a[3]) : NULL, *m = nin == 5 ? str(&a[4]) : NULL, *val;
		uint32_t fd = 0;
		if (!e || !d || !n || !m || nout != 1)
			return AEE_EBADPARM;
		*what = n;
		if (n[0] == '/' || env(e, &val)) {
			r = sfs_open(n, m, &fd);
		} else {
			char dl = d[0] ? d[0] : ';';
			r = SFS_ENOENT;
			for (const char *s = val; *s && r;) {
				const char *t = strchr(s, dl);
				size_t l = t ? (size_t)(t - s) : strlen(s);
				char full[200];
				if (l && !cat3(full, sizeof(full), s, l, n))
					r = sfs_open(full, m, &fd);
				s += l + (t ? 1 : 0);
			}
		}
		if (!r)
			p32(&a[5], 0, fd);
		break;
	}
	case 2: case 3: case 11: case 23: {	/* fflush / fclose / rewind / fsync: in {fd} */
		uint32_t h = g32(p0, 0);
		r = mid == 3 ? sfs_close(h) : mid == 11 ? sfs_seek(h, 0, 0) : sfs_tell(h, &(uint32_t){ 0 });
		break;
	}
	case 4: case 20: {	/* fread: in {fd, len}, out {read, eof} buf; fgets: in {fd, len}, out {eof} buf */
		uint32_t h = g32(p0, 0), got = 0;
		int eof = 0;
		if (nin != 1 || nout != 2)
			return AEE_EBADPARM;
		if (mid == 4) {
			r = sfs_read(h, a[2].p, a[2].len, &got, &eof);
			p32(&a[1], 0, got);
			p32(&a[1], 4, (uint32_t)eof);
		} else {
			r = sfs_gets(h, a[2].p, a[2].len, &eof);
			p32(&a[1], 0, (uint32_t)eof);
		}
		break;
	}
	case 5: {	/* fwrite: in {fd, len} buf, out {written, eof} */
		uint32_t h = g32(p0, 0), put = 0;
		if (nin != 2 || nout != 1)
			return AEE_EBADPARM;
		r = sfs_write(h, a[1].p, a[1].len, &put);
		p32(&a[2], 0, put);
		p32(&a[2], 4, 0);
		if (!r && a[1].len && !put)
			r = AEE_EFAILED;
		break;
	}
	case 8: case 12: case 13: {	/* ftell / feof / ferror: in {fd}, out {int} */
		uint32_t h = g32(p0, 0), v = 0;
		int eof = 0;
		if (nout != 1)
			return AEE_EBADPARM;
		r = mid == 8 ? sfs_tell(h, &v) : sfs_eof(h, &eof);
		if (mid == 12)
			v = (uint32_t)eof;
		if (mid == 13)
			v = 0;
		p32(&a[1], 0, v);
		break;
	}
	case 9:		/* fseek: in {fd, off, whence} */
		r = sfs_seek(g32(p0, 0), (int32_t)g32(p0, 4), g32(p0, 8));
		break;
	case 10: {	/* flen: in {fd}, out {u64} */
		uint64_t l = 0;
		if (nout != 1)
			return AEE_EBADPARM;
		r = sfs_len(g32(p0, 0), &l);
		if (!r && a[1].len >= 8)
			memcpy(a[1].p, &l, 8);
		break;
	}
	case 15: {	/* print_string: in {len} str */
		const char *s = nin == 2 ? str(&a[1]) : NULL;
		*what = s ? s : "?";
		break;
	}
	case 16: {	/* getenv: in {nameLen, valLen} name, out {valLenReq} val */
		const char *n = nin == 2 ? str(&a[1]) : NULL, *val;
		if (!n || nout != 2)
			return AEE_EBADPARM;
		*what = n;
		if (env(n, &val))
			return -1;
		p32(&a[2], 0, (uint32_t)strlen(val) + 1);
		if (a[3].len > strlen(val))
			memcpy(a[3].p, val, strlen(val) + 1);
		else
			r = AEE_EBADPARM;
		break;
	}
	case 21: {	/* get_search_paths_with_env (ios-sweet's guessed layout) */
		const char *e = nin >= 3 ? str(&a[1]) : NULL, *d = nin >= 3 ? str(&a[2]) : NULL, *val;
		if (!e || !d || nin != 4 || nout < 1)
			return AEE_EUNSUPPORTED;
		*what = e;
		if (env(e, &val))
			return -1;
		char dl = d[0] ? d[0] : ';';
		uint32_t np = 0, mx = 0;
		for (const char *s = val; *s; np++) {
			const char *t = strchr(s, dl);
			uint32_t l = (uint32_t)(t ? (size_t)(t - s) : strlen(s));
			mx = l + 1 > mx ? l + 1 : mx;
			struct rarg *o = &a[nin + 1 + np];
			if (nin + 1 + np < nin + nout && o->len >= l + 1) {
				memcpy(o->p, s, l);
				((char *)o->p)[l] = 0;
			}
			s += l + (t ? 1 : 0);
		}
		p32(&a[nin], 0, np);
		if (a[nin].len >= 6) {
			uint16_t m16 = (uint16_t)mx;
			memcpy((uint8_t *)a[nin].p + 4, &m16, 2);
		}
		break;
	}
	case 22: case 26: case 29: case 31: {	/* fileExists / opendir / mkdir / stat: a path in a[1] */
		const char *n = nin == 2 ? str(&a[1]) : NULL;
		if (!n)
			return AEE_EBADPARM;
		*what = n;
		if (mid == 22) {	/* out {bool} */
			uint64_t sz;
			uint32_t mode;
			if (nout == 1 && a[2].len)
				((uint8_t *)a[2].p)[0] = !sfs_stat(n, &sz, &mode);
			r = nout == 1 ? 0 : AEE_EBADPARM;
		} else if (mid == 26) {	/* out {u64 dir} */
			uint64_t dh = 0;
			r = sfs_opendir(n, &dh);
			if (!r && nout == 1 && a[2].len >= 8)
				memcpy(a[2].p, &dh, 8);
		} else if (mid == 29) {
			r = sfs_mkdir(n);
		} else {	/* stat, out 96 bytes apps_std_STAT */
			uint64_t sz = 0;
			uint32_t mode = 0;
			r = sfs_stat(n, &sz, &mode);
			if (r)
				break;
			uint64_t s[12] = { 96, 1, 1, (uint64_t)mode | (1ull << 32), 0, sz, 0, 0, 0, 0, 0, 0 };
			if (nout == 1 && a[2].len >= 96)
				memcpy(a[2].p, s, 96);
			else
				r = AEE_EBADPARM;
		}
		break;
	}
	case 27: case 28: {	/* closedir: in {u64}; readdir: in {u64}, out {ino, name[255], pad} eof@260 */
		uint64_t dh = 0;
		if (p0->len >= 8)
			memcpy(&dh, p0->p, 8);
		if (mid == 27) {
			r = sfs_closedir(dh);
			break;
		}
		if (nout != 1 || a[1].len < 264)
			return AEE_EBADPARM;
		memset(a[1].p, 0, 264);
		int eof = 0;
		r = sfs_readdir(dh, (char *)a[1].p + 4, 255, &eof);
		if (!r && !eof)
			p32(&a[1], 0, 1);
		if (!r && eof)
			p32(&a[1], 260, 1);
		break;
	}
	case 24: case 33: {	/* fremove in {len} name; frename in {oldLen, newLen} old new */
		const char *n = nin >= 2 ? str(&a[1]) : NULL, *n2 = mid == 33 && nin == 3 ? str(&a[2]) : NULL;
		if (!n || (mid == 33 && !n2))
			return AEE_EBADPARM;
		*what = n;
		r = mid == 24 ? sfs_remove(n) : sfs_rename(n, n2);
		break;
	}
	case 30: case 32:	/* rmdir / ftrunc: refused */
		r = SFS_EROFS;
		break;
	default:
		r = AEE_EUNSUPPORTED;
	}
	return r;
}

/* apps_remotectl (reverse handle 0): open in {nameLen, dlerrLen} name, out {handle, nErr} dlerr; close m 1 */
static int remotectl(uint32_t sc, struct rarg *a)
{
	n_ctl++;
	if (SC_METHOD(sc) == 1) {
		if (SC_OUT(sc) >= 1)
			p32(&a[1], 0, 0);
		return 0;
	}
	const char *n = SC_METHOD(sc) == 0 && SC_IN(sc) == 2 && SC_OUT(sc) == 2 ? str(&a[1]) : NULL;
	if (!n)
		return AEE_EUNSUPPORTED;
	uint32_t h = !strcmp(n, "apps_std") ? RH_APPS_STD : !strcmp(n, "apps_mem") ? RH_APPS_MEM :
		     !strcmp(n, "adspmsgd_apps") ? RH_MSGD : 0;
	int r = h ? 0 : 6;	/* AEE_EUNABLETOLOAD for modules we do not have (guess) */
	p32(&a[2], 0, h);
	p32(&a[2], 4, (uint32_t)r);
	if (!h && a[3].len > 16)
		memcpy(a[3].p, "not on this AP", 15);
	kprintf("RPC: APPS_REMOTECTL OPEN \"%s\" -> HANDLE %x ERR %d\n", n, h, r);
	return r;
}

static int dispatch(struct sess *s, uint32_t h, uint32_t sc, struct rarg *a)
{
	if (h == H_REMOTECTL)
		return remotectl(sc, a);
	if (h == RH_APPS_STD) {
		const char *what = "";
		int r = apps_std(sc, a, &what);
		uint32_t mid = SC_METHOD(sc) == 31 && a[0].len >= 4 ? g32(&a[0], 0) : SC_METHOD(sc);
		if (mid == 15)
			kprintf("RPC: %s PRINT \"%s\"\n", s->name, what);
		else if (verb && ((r && n_err < 40) || ((mid == 24 || mid == 33) && n_std[mid] <= 10)))
			kprintf("RPC: %s %s %s -> %d\n", s->name, mid < NSTDNAME ? std_name[mid] : "?", what, r);
		return r;
	}
	n_other++;
	if (n_other <= 10)
		kprintf("RPC: %s <- HANDLE %x M %u IN %u OUT %u: UNSUPPORTED\n", s->name, h, SC_METHOD(sc), SC_IN(sc),
			SC_OUT(sc));
	return AEE_EUNSUPPORTED;
}

/* ---- the listener loop: adsp_listener_next2 (handle 3, method 4, in 2 out 2) ---- */
static void next2(struct sess *s)
{
	s->n2_in[0] = s->prev_ctx;
	s->n2_in[1] = (uint32_t)s->prev_result;
	s->n2_in[2] = s->prev_result ? 0 : s->obuf_len;	/* no out bufs with an error result (quic) */
	s->n2_in[3] = BUFS_LEN;
	struct rarg a[4] = { { s->n2_in, 16 }, { s->obuf, s->n2_in[2] }, { s->n2_out, 16 }, { s->n2_bufs, BUFS_LEN } };
	if (invoke(s, H_LISTENER, SC_MAKE(4, 2, 2), a))
		s->state = 6;
}

/* unpack the DSP's packed in bufs + out lens (quic listener_buf.h), run it, pack the out bufs for the reply */
static void serve(struct sess *s)
{
	uint32_t ctx = s->n2_out[0], h = s->n2_out[1], sc = s->n2_out[2], req = s->n2_out[3];
	uint32_t nin = SC_IN(sc), nout = SC_OUT(sc), o = 0, w = 0;
	struct rarg a[MAXARGS];
	int r = 0;
	s->prev_ctx = ctx;
	s->obuf_len = 0;
	s->calls++;
	if (req > BUFS_LEN || nin + nout > MAXARGS || SC_HANDLES(sc)) {
		s->prev_result = AEE_EBADPARM;
		n_err++;
		return;
	}
	for (uint32_t i = 0; i < nin && !r; i++) {
		uint32_t l;
		if (o + 4 > req) {
			r = AEE_EBADPARM;
			break;
		}
		memcpy(&l, s->n2_bufs + o, 4);
		o += 4;
		if (l)
			o = align(o, 8);
		if (o + l > req)
			r = AEE_EBADPARM;
		a[i].p = s->n2_bufs + o;
		a[i].len = l;
		o += l;
	}
	for (uint32_t i = 0; i < nout && !r; i++) {
		uint32_t l;
		if (o + 4 > req || w + 4 > OBUF_MAX) {
			r = AEE_EBADPARM;
			break;
		}
		memcpy(&l, s->n2_bufs + o, 4);
		o += 4;
		memcpy(s->obuf + w, &l, 4);
		w += 4;
		if (l)
			w = align(w, 8);
		if (w + l > OBUF_MAX) {
			r = AEE_EBADPARM;
			break;
		}
		if (l <= 512)		/* small result structs zeroed; data buffers are written by the call */
			memset(s->obuf + w, 0, l);
		a[nin + i].p = s->obuf + w;
		a[nin + i].len = l;
		w += l;
	}
	if (!r) {
		r = dispatch(s, h, sc, a);
		s->obuf_len = w;
	}
	if (r)
		n_err++;
	s->prev_result = r;
}

static void sess_attach(struct sess *s)
{
	static uint32_t t[2];
	uint32_t *tp = &t[s == &s_sns];
	*tp = s->client;
	s->state = 1;
	kprintf("RPC: ATTACHING TO THE %s (PD %u, CLIENT %x, DSP %lx+%x)\n", s->name, s->pd, s->client,
		(unsigned long)s->dsp, s->size);
	struct rarg a[1] = { { tp, 4 } };
	if (invoke(s, H_PROCESS_GROUP, SC_MAKE(0, 1, 0), a))
		s->state = 6;
}

static void sess_rx(struct sess *s, int32_t ret)
{
	switch (s->state) {
	case 1: {	/* attach done: remotectl_open("adsp_default_listener") */
		kprintf("RPC: %s ATTACH -> %d\n", s->name, ret);
		if (ret) {
			s->state = 6;
			return;
		}
		static char name[] = "adsp_default_listener", dlerr[256];
		static uint32_t pin[2], pout[2][2];
		uint32_t *po = pout[s == &s_sns];
		pin[0] = sizeof(name);
		pin[1] = sizeof(dlerr);
		struct rarg a[4] = { { pin, 8 }, { name, sizeof(name) }, { po, 8 }, { dlerr, sizeof(dlerr) } };
		s->state = 2;
		if (invoke(s, H_REMOTECTL, SC_MAKE(0, 2, 2), a))
			s->state = 6;
		return;
	}
	case 2: {
		uint32_t *po = s->cur[2].p;
		s->listener_h = po[0];
		kprintf("RPC: %s REMOTECTL_OPEN ADSP_DEFAULT_LISTENER -> %d HANDLE %x NERR %d\n", s->name, ret, po[0],
			(int)po[1]);
		if (ret || po[1]) {
			s->state = 6;
			return;
		}
		s->state = 3;
		if (invoke(s, s->listener_h, SC_MAKE(0, 0, 0), NULL))	/* adsp_default_listener_register */
			s->state = 6;
		return;
	}
	case 3:
		kprintf("RPC: %s LISTENER REGISTER -> %d\n", s->name, ret);
		if (ret) {
			s->state = 6;
			return;
		}
		s->state = 4;
		if (invoke(s, H_LISTENER, SC_MAKE(3, 0, 0), NULL))	/* adsp_listener_init2 */
			s->state = 6;
		return;
	case 4:
		kprintf("RPC: %s LISTENER INIT2 -> %d, SERVING\n", s->name, ret);
		if (ret) {
			s->state = 6;
			return;
		}
		s->state = 5;
		next2(s);
		/* the sensors PD only once the root listener serves (the reference does the same) */
		if (s == &s_root && !s_sns.state)
			sess_attach(&s_sns);
		return;
	case 5:
		if (ret) {	/* quic: retry once with the error as the result, then give up */
			if (s->n2_retry++) {
				kprintf("RPC: %s NEXT2 FAILED TWICE (%d): LISTENER STOPS\n", s->name, ret);
				s->state = 6;
				return;
			}
			s->prev_result = ret;
			next2(s);
			return;
		}
		s->n2_retry = 0;
		serve(s);
		next2(s);
		return;
	}
}

void fastrpc_rx(const uint8_t *p, size_t n)
{
	uint64_t ctx;
	int32_t ret;
	if (n < 12)
		return;
	memcpy(&ctx, p, 8);
	memcpy(&ret, p + 8, 4);
	struct sess *s = s_root.state && (ctx & ~3ull) == (s_root.cur_ctx & ~3ull) ? &s_root :
			 s_sns.state && (ctx & ~3ull) == (s_sns.cur_ctx & ~3ull) ? &s_sns : NULL;
	if (!s) {
		if (n_dropped++ < 5)
			kprintf("RPC: RX FOR CTX %lx DROPPED\n", (unsigned long)ctx);
		return;
	}
	if (!ret)
		fetch_outs(s);
	sess_rx(s, ret);
}

int fastrpc_start(fastrpc_send_fn send, uint8_t *dma, uint64_t dsp, int verbose)
{
	tx = send, dma_cpu = dma, dsp_base = dsp, verb = verbose;
	memset(dma, 0, FASTRPC_DMA_SIZE);
	s_root.cpu = dma, s_root.dsp = dsp, s_root.size = FASTRPC_DMA_SIZE / 2, s_root.client = TGID;
	s_sns.cpu = dma + FASTRPC_DMA_SIZE / 2, s_sns.dsp = dsp + FASTRPC_DMA_SIZE / 2;
	s_sns.size = FASTRPC_DMA_SIZE / 2, s_sns.client = TGID + 1;
	sess_attach(&s_root);
	return s_root.state == 6 ? -1 : 0;
}

static const char *const st_names[] = { "OFF", "ATTACH", "REMOTECTL_OPEN", "REGISTER", "INIT2", "SERVING", "STOPPED" };

const char *fastrpc_state_name(int st) { return st >= 0 && st <= 6 ? st_names[st] : "?"; }

void fastrpc_state(struct fastrpc_state *o)
{
	uint32_t std = 0;
	for (unsigned i = 0; i < 40; i++)
		std += n_std[i];
	o->root = s_root.state, o->sns = s_sns.state;
	o->root_calls = s_root.calls, o->sns_calls = s_sns.calls, o->invokes = seq, o->errors = n_err;
	o->std_calls = std, o->ctl_calls = n_ctl, o->other_calls = n_other, o->dropped = n_dropped;
}

void fastrpc_summary(void)
{
	kprintf("RPC: ROOT PD %s (%u CALLS), SENSORS PD %s (%u CALLS), %u INVOKES, %u REMOTECTL, %u OTHER, %u ERRORS\n",
		fastrpc_state_name(s_root.state), s_root.calls, fastrpc_state_name(s_sns.state), s_sns.calls, seq, n_ctl,
		n_other, n_err);
	kprintf("RPC: APPS_STD:");
	for (unsigned i = 0; i < 40; i++)
		if (n_std[i])
			kprintf(" %s x%u", i < NSTDNAME ? std_name[i] : "?", n_std[i]);
	kprintf("\n");
	const struct sfs_stats *f = sfs_stats();
	kprintf("SFS: %u OPENS (%u FAILED), %u READS %u BYTES, %u WRITES %u BYTES, %u RENAMES %u REMOVES %u MKDIRS; "
		"PERSIST %u FILES %u BYTES, POOL %u OF %u\n", f->opens, f->open_fail, f->reads, f->read_bytes, f->writes,
		f->write_bytes, f->renames, f->removes, f->mkdirs, f->persist_files, f->persist_bytes, f->pool_used,
		f->pool_size);
	kprintf("SFS: %u MISSING:", f->n_missing);
	for (unsigned i = 0; i < f->n_missing && i < 16; i++)
		kprintf(" %s", f->missing[i]);
	kprintf("\n");
}
