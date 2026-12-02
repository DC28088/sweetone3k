/* In-memory files for the ADSP's reverse FastRPC file calls (see sensorfs.h). */
#include <string.h>
#include "sensorfs.h"
#include "payload.h"

enum { K_NONE, K_PAY, K_SOC0, K_PERS };

#define NPERS		512
#define POOL_SIZE	(3u << 20)
#define NFD		32
#define NDIR		8
#define PATH_MAX_	160

static const uint8_t *pay;
static struct sfs_stats st;

/* soc0 values as ios-sweet served them (2026-11-09: without them no sensor config matches); nothing device-unique */
static const struct { const char *name, *val; } soc0[] = {
	{ "hw_platform", "SWEET\n" }, { "g_hw_platform", "SWEET\n" },
	{ "platform_subtype_id", "0\n" }, { "g_platform_subtype_id", "0\n" },
	{ "platform_version", "65536\n" }, { "g_platform_version", "65536\n" },
	{ "platform_subtype", "Unknown\n" }, { "soc_id", "365\n" }, { "revision", "1.0\n" },
};
#define NSOC0 (sizeof(soc0) / sizeof(soc0[0]))

static struct pfile {
	char name[96];
	uint8_t used, is_dir;
	uint8_t *data;
	uint32_t size, cap;
} pers[NPERS];
static uint8_t pool[POOL_SIZE] __attribute__((aligned(64)));
static uint32_t pool_used;

static struct fdesc {
	uint8_t used, kind, rd, wr, app;
	const uint8_t *ro;
	uint32_t size, pos;
	int pi;			/* persist index */
} fds[NFD];

static struct dirh {
	uint8_t used, kind;
	char key[PATH_MAX_];
	uint32_t cursor;
} dirs[NDIR];

void sfs_init(const uint8_t *payload)
{
	pay = payload;
	memset(&st, 0, sizeof(st));
	memset(pers, 0, sizeof(pers));
	memset(fds, 0, sizeof(fds));
	memset(dirs, 0, sizeof(dirs));
	pool_used = 0;
	st.pool_size = POOL_SIZE;
	/* the directories ios-sweet pre-created in its persist store (wland 0023) */
	sfs_mkdir("/persist/sensors/registry");
	sfs_mkdir("/persist/sensors/registry/registry");
	st.mkdirs = 0;
}

const struct sfs_stats *sfs_stats(void)
{
	st.persist_files = 0, st.persist_bytes = 0;
	for (unsigned i = 0; i < NPERS; i++)
		if (pers[i].used && !pers[i].is_dir)
			st.persist_files++, st.persist_bytes += pers[i].size;
	st.pool_used = pool_used;
	return &st;
}

static void note_missing(const char *p)
{
	for (unsigned i = 0; i < st.n_missing && i < 16; i++)
		if (!strcmp(st.missing[i], p))
			return;
	if (st.n_missing < 16) {
		size_t l = strlen(p);
		if (l > sizeof(st.missing[0]) - 1)
			l = sizeof(st.missing[0]) - 1;
		memcpy(st.missing[st.n_missing], p, l);
		st.missing[st.n_missing][l] = 0;
	}
	st.n_missing++;
}

static int starts(const char *p, const char *pre)
{
	size_t l = strlen(pre);
	return !strncmp(p, pre, l) && (p[l] == 0 || p[l] == '/');
}

static int put(char *out, size_t cap, const char *a, const char *b)
{
	size_t la = strlen(a), lb = strlen(b);
	if (la + lb + 1 > cap)
		return SFS_ENAMETOOLONG;
	memcpy(out, a, la);
	memcpy(out + la, b, lb + 1);
	return 0;
}

/* fold ".", "..", "//" of an absolute path */
static int norm(const char *in, char *out, size_t cap)
{
	size_t n = 0;
	if (in[0] != '/')
		return SFS_EACCES;
	out[0] = 0;
	const char *s = in;
	while (*s) {
		while (*s == '/')
			s++;
		if (!*s)
			break;
		const char *e = s;
		while (*e && *e != '/')
			e++;
		size_t l = (size_t)(e - s);
		if (l == 1 && s[0] == '.') {
		} else if (l == 2 && s[0] == '.' && s[1] == '.') {
			if (!n)
				return SFS_EACCES;
			while (n && out[n] != '/')
				n--;
			out[n] = 0;
		} else {
			if (n + 1 + l + 1 > cap)
				return SFS_ENAMETOOLONG;
			out[n++] = '/';
			memcpy(out + n, s, l);
			n += l;
			out[n] = 0;
		}
		s = e;
	}
	if (!n) {
		out[0] = '/', out[1] = 0;
	}
	return 0;
}

/* DSP path -> kind + key: payload "s/..."/"d/...", soc0 name, persist relative name ("" = its root) */
static int map(const char *in, char *key, size_t cap, int *kind)
{
	char p[PATH_MAX_];
	*kind = K_NONE;
	if (in[0] != '/') {
		if (strstr(in, ".."))
			return SFS_EACCES;
		*kind = K_PAY;
		return put(key, cap, "d/", in);
	}
	int e = norm(in, p, sizeof(p));
	if (e)
		return e;
	static const char *libs[] = { "/vendor/lib/rfsa/adsp", "/vendor/dsp", "/usr/lib/qcom/adsp", "/dsp" };
	if (starts(p, "/vendor/etc/sensors")) {
		*kind = K_PAY;
		return put(key, cap, "s", p + strlen("/vendor/etc/sensors"));
	}
	for (unsigned i = 0; i < sizeof(libs) / sizeof(libs[0]); i++)
		if (starts(p, libs[i])) {
			*kind = K_PAY;
			return put(key, cap, "d", p + strlen(libs[i]));
		}
	if (starts(p, "/sys/devices/soc0")) {
		*kind = K_SOC0;
		const char *r = p + strlen("/sys/devices/soc0");
		return put(key, cap, "", *r ? r + 1 : r);
	}
	const char *pr = starts(p, "/persist/sensors") ? p + strlen("/persist/sensors") :
			 starts(p, "/mnt/vendor/persist/sensors") ? p + strlen("/mnt/vendor/persist/sensors") : 0;
	if (pr) {
		*kind = K_PERS;
		return put(key, cap, "", *pr ? pr + 1 : pr);
	}
	return SFS_ENOENT;
}

/* ---- payload ---- */
static int pay_file(const char *key, struct payload_file *f)
{
	return pay && strlen(key) < 48 && !payload_find(pay, key, f) ? 0 : -1;
}

static int pay_dir(const char *key)
{
	size_t l = strlen(key);
	uint32_t n = payload_count(pay);
	for (uint32_t i = 0; i < n; i++) {
		const char *nm;
		struct payload_file f;
		if (!payload_entry(pay, i, &nm, &f) && !strncmp(nm, key, l) && nm[l] == '/')
			return 1;
	}
	return 0;
}

/* ---- persist ---- */
static int pers_find(const char *name, int dir)
{
	for (int i = 0; i < NPERS; i++)
		if (pers[i].used && pers[i].is_dir == dir && !strcmp(pers[i].name, name))
			return i;
	return -1;
}

static int pers_isdir(const char *name)
{
	if (!name[0] || pers_find(name, 1) >= 0)
		return 1;
	size_t l = strlen(name);
	for (int i = 0; i < NPERS; i++)
		if (pers[i].used && !strncmp(pers[i].name, name, l) && pers[i].name[l] == '/')
			return 1;
	return 0;
}

static int pers_new(const char *name, int dir)
{
	if (strlen(name) >= sizeof(pers[0].name))
		return -SFS_ENAMETOOLONG;
	for (int i = 0; i < NPERS; i++)
		if (!pers[i].used) {
			memset(&pers[i], 0, sizeof(pers[i]));
			pers[i].used = 1, pers[i].is_dir = (uint8_t)dir;
			memcpy(pers[i].name, name, strlen(name) + 1);
			return i;
		}
	return -SFS_ENOMEM;
}

static int pers_grow(struct pfile *f, uint32_t need)
{
	if (need <= f->cap)
		return 0;
	uint32_t cap = f->cap ? f->cap * 2 : 1024;
	while (cap < need)
		cap *= 2;
	cap = (cap + 63) & ~63u;
	if (pool_used + cap > POOL_SIZE)
		return SFS_ENOMEM;
	uint8_t *d = pool + pool_used;
	pool_used += cap;
	if (f->size)
		memcpy(d, f->data, f->size);
	f->data = d, f->cap = cap;		/* the old space is not reused (one boot, a few hundred writes) */
	return 0;
}

/* ---- files ---- */
int sfs_open(const char *path, const char *mode, uint32_t *fdo)
{
	char key[PATH_MAX_];
	int kind, e = map(path, key, sizeof(key), &kind);
	int rd = 0, wr = 0, trunc = 0, app = 0, create = 0;
	if (mode[0] == 'r')
		rd = 1;
	else if (mode[0] == 'w')
		wr = trunc = create = 1;
	else if (mode[0] == 'a')
		wr = app = create = 1;
	else
		return SFS_EINVAL;
	if (strchr(mode, '+'))
		rd = wr = 1;
	st.opens++;
	if (e) {
		st.open_fail++;
		note_missing(path);
		return e;
	}
	int fd;
	for (fd = 0; fd < NFD && fds[fd].used; fd++)
		;
	if (fd == NFD)
		return SFS_EMFILE;
	struct fdesc *d = &fds[fd];
	memset(d, 0, sizeof(*d));
	d->kind = (uint8_t)kind, d->rd = (uint8_t)rd, d->wr = (uint8_t)wr, d->app = (uint8_t)app, d->pi = -1;
	if (kind == K_PAY || kind == K_SOC0) {
		if (wr) {
			st.open_fail++;
			return SFS_EROFS;
		}
		if (kind == K_PAY) {
			struct payload_file f;
			if (pay_file(key, &f)) {
				st.open_fail++;
				note_missing(path);
				return pay_dir(key) ? SFS_EISDIR : SFS_ENOENT;
			}
			d->ro = f.data, d->size = (uint32_t)f.size;
		} else {
			unsigned i;
			for (i = 0; i < NSOC0 && strcmp(soc0[i].name, key); i++)
				;
			if (i == NSOC0) {
				st.open_fail++;
				note_missing(path);
				return SFS_ENOENT;
			}
			d->ro = (const uint8_t *)soc0[i].val, d->size = (uint32_t)strlen(soc0[i].val);
		}
	} else {
		if (pers_isdir(key) && pers_find(key, 0) < 0) {
			st.open_fail++;
			return SFS_EISDIR;
		}
		int pi = pers_find(key, 0);
		if (pi < 0) {
			if (!create) {
				st.open_fail++;
				note_missing(path);
				return SFS_ENOENT;
			}
			pi = pers_new(key, 0);
			if (pi < 0) {
				st.open_fail++;
				return -pi;
			}
		}
		if (trunc)
			pers[pi].size = 0;
		d->pi = pi;
		d->pos = app ? pers[pi].size : 0;
	}
	d->used = 1;
	*fdo = (uint32_t)fd + 1;
	return 0;
}

static struct fdesc *getfd(uint32_t fd)
{
	return fd >= 1 && fd <= NFD && fds[fd - 1].used ? &fds[fd - 1] : 0;
}

static uint32_t fsize(const struct fdesc *d)
{
	return d->pi >= 0 ? pers[d->pi].size : d->size;
}

static const uint8_t *fdata(const struct fdesc *d)
{
	return d->pi >= 0 ? pers[d->pi].data : d->ro;
}

int sfs_close(uint32_t fd)
{
	struct fdesc *d = getfd(fd);
	if (!d)
		return SFS_EBADF;
	d->used = 0;
	return 0;
}

int sfs_read(uint32_t fd, void *buf, uint32_t len, uint32_t *got, int *eof)
{
	struct fdesc *d = getfd(fd);
	if (!d || !d->rd)
		return SFS_EBADF;
	uint32_t sz = fsize(d), n = d->pos < sz ? sz - d->pos : 0;
	if (n > len)
		n = len;
	if (n)
		memcpy(buf, fdata(d) + d->pos, n);
	d->pos += n;
	*got = n;
	*eof = n < len;
	st.reads++, st.read_bytes += n;
	return 0;
}

int sfs_gets(uint32_t fd, char *buf, uint32_t len, int *eof)
{
	struct fdesc *d = getfd(fd);
	if (!d || !d->rd)
		return SFS_EBADF;
	uint32_t sz = fsize(d), n = 0;
	const uint8_t *p = fdata(d);
	while (n + 1 < len && d->pos < sz) {
		char c = (char)p[d->pos++];
		buf[n++] = c;
		if (c == '\n')
			break;
	}
	if (len)
		buf[n] = 0;
	*eof = d->pos >= sz;
	st.reads++, st.read_bytes += n;
	return 0;
}

int sfs_write(uint32_t fd, const void *buf, uint32_t len, uint32_t *put_)
{
	struct fdesc *d = getfd(fd);
	*put_ = 0;
	if (!d || !d->wr || d->pi < 0)
		return SFS_EBADF;
	struct pfile *f = &pers[d->pi];
	if (d->app)
		d->pos = f->size;
	int e = pers_grow(f, d->pos + len);
	if (e)
		return e;
	if (d->pos > f->size)
		memset(f->data + f->size, 0, d->pos - f->size);
	memcpy(f->data + d->pos, buf, len);
	d->pos += len;
	if (d->pos > f->size)
		f->size = d->pos;
	*put_ = len;
	st.writes++, st.write_bytes += len;
	return 0;
}

int sfs_seek(uint32_t fd, int32_t off, uint32_t whence)
{
	struct fdesc *d = getfd(fd);
	if (!d)
		return SFS_EBADF;
	int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)d->pos : whence == 2 ? (int64_t)fsize(d) : -1;
	if (base < 0 || base + off < 0)
		return SFS_EINVAL;
	d->pos = (uint32_t)(base + off);
	return 0;
}

int sfs_tell(uint32_t fd, uint32_t *pos)
{
	struct fdesc *d = getfd(fd);
	if (!d)
		return SFS_EBADF;
	*pos = d->pos;
	return 0;
}

int sfs_len(uint32_t fd, uint64_t *len)
{
	struct fdesc *d = getfd(fd);
	if (!d)
		return SFS_EBADF;
	*len = fsize(d);
	return 0;
}

int sfs_eof(uint32_t fd, int *eof)
{
	struct fdesc *d = getfd(fd);
	if (!d)
		return SFS_EBADF;
	*eof = d->pos >= fsize(d);
	return 0;
}

int sfs_stat(const char *path, uint64_t *size, uint32_t *mode)
{
	char key[PATH_MAX_];
	int kind, e = map(path, key, sizeof(key), &kind);
	if (e)
		return e;
	*size = 0;
	if (kind == K_PAY) {
		struct payload_file f;
		if (!pay_file(key, &f)) {
			*size = f.size, *mode = 0100444;
			return 0;
		}
		if (!strcmp(key, "s") || !strcmp(key, "d") || pay_dir(key)) {
			*mode = 040755;
			return 0;
		}
	} else if (kind == K_SOC0) {
		if (!key[0]) {
			*mode = 040755;
			return 0;
		}
		for (unsigned i = 0; i < NSOC0; i++)
			if (!strcmp(soc0[i].name, key)) {
				*size = strlen(soc0[i].val), *mode = 0100444;
				return 0;
			}
	} else {
		int pi = pers_find(key, 0);
		if (pi >= 0) {
			*size = pers[pi].size, *mode = 0100644;
			return 0;
		}
		if (pers_isdir(key)) {
			*mode = 040755;
			return 0;
		}
	}
	return SFS_ENOENT;
}

/* ---- directories ---- */
int sfs_opendir(const char *path, uint64_t *dh)
{
	uint64_t sz;
	uint32_t mode;
	int e = sfs_stat(path, &sz, &mode);
	if (e) {
		note_missing(path);
		return e;
	}
	if (!(mode & 040000))
		return SFS_ENOTDIR;
	int i;
	for (i = 0; i < NDIR && dirs[i].used; i++)
		;
	if (i == NDIR)
		return SFS_EMFILE;
	int kind;
	map(path, dirs[i].key, sizeof(dirs[i].key), &kind);
	dirs[i].kind = (uint8_t)kind, dirs[i].cursor = 0, dirs[i].used = 1;
	*dh = (uint64_t)i + 1;
	return 0;
}

/* immediate child of key in full ("" = top level); length into *cl, or 0 */
static size_t child(const char *key, const char *full, const char **c)
{
	size_t l = strlen(key);
	if (l) {
		if (strncmp(full, key, l) || full[l] != '/')
			return 0;
		full += l + 1;
	}
	if (!*full)
		return 0;
	const char *e = full;
	while (*e && *e != '/')
		e++;
	*c = full;
	return (size_t)(e - full);
}

int sfs_readdir(uint64_t dh, char *name, uint32_t cap, int *eof)
{
	struct dirh *d = dh >= 1 && dh <= NDIR && dirs[dh - 1].used ? &dirs[dh - 1] : 0;
	if (!d)
		return SFS_EBADF;
	*eof = 0;
	for (;; d->cursor++) {
		const char *full = 0, *c = 0;
		size_t cl = 0;
		if (d->kind == K_PAY) {
			struct payload_file f;
			if (d->cursor >= payload_count(pay))
				break;
			if (payload_entry(pay, d->cursor, &full, &f))
				continue;
			cl = child(d->key, full, &c);
			/* skip a child an earlier entry already produced (subdirectories) */
			for (uint32_t j = 0; cl && j < d->cursor; j++) {
				const char *f2, *c2;
				struct payload_file g;
				if (!payload_entry(pay, j, &f2, &g)) {
					size_t l2 = child(d->key, f2, &c2);
					if (l2 == cl && !strncmp(c2, c, cl))
						cl = 0;
				}
			}
		} else if (d->kind == K_SOC0) {
			if (d->cursor >= NSOC0)
				break;
			c = soc0[d->cursor].name, cl = strlen(c);
		} else {
			if (d->cursor >= NPERS)
				break;
			if (!pers[d->cursor].used)
				continue;
			cl = child(d->key, pers[d->cursor].name, &c);
			for (uint32_t j = 0; cl && j < d->cursor; j++) {
				const char *c2;
				if (pers[j].used && child(d->key, pers[j].name, &c2) == cl && !strncmp(c2, c, cl))
					cl = 0;
			}
		}
		if (!cl)
			continue;
		if (cl + 1 > cap)
			cl = cap - 1;
		memcpy(name, c, cl);
		name[cl] = 0;
		d->cursor++;
		return 0;
	}
	*eof = 1;
	if (cap)
		name[0] = 0;
	return 0;
}

int sfs_closedir(uint64_t dh)
{
	if (dh < 1 || dh > NDIR || !dirs[dh - 1].used)
		return SFS_EBADF;
	dirs[dh - 1].used = 0;
	return 0;
}

int sfs_mkdir(const char *path)
{
	char key[PATH_MAX_];
	int kind, e = map(path, key, sizeof(key), &kind);
	if (e)
		return e;
	if (kind != K_PERS)
		return SFS_EROFS;
	st.mkdirs++;
	if (pers_isdir(key))
		return 0;
	int pi = pers_new(key, 1);
	return pi < 0 ? -pi : 0;
}

int sfs_remove(const char *path)
{
	char key[PATH_MAX_];
	int kind, e = map(path, key, sizeof(key), &kind);
	if (e)
		return e;
	if (kind != K_PERS)
		return SFS_EROFS;
	int pi = pers_find(key, 0);
	if (pi < 0)
		return SFS_ENOENT;
	pers[pi].used = 0;
	st.removes++;
	return 0;
}

int sfs_rename(const char *from, const char *to)
{
	char k1[PATH_MAX_], k2[PATH_MAX_];
	int kind1, kind2, e = map(from, k1, sizeof(k1), &kind1);
	if (!e)
		e = map(to, k2, sizeof(k2), &kind2);
	if (e)
		return e;
	if (kind1 != K_PERS || kind2 != K_PERS)
		return SFS_EROFS;
	int pi = pers_find(k1, 0);
	if (pi < 0)
		return SFS_ENOENT;
	if (strlen(k2) >= sizeof(pers[0].name))
		return SFS_ENAMETOOLONG;
	int old = pers_find(k2, 0);
	if (old >= 0 && old != pi)
		pers[old].used = 0;
	memcpy(pers[pi].name, k2, strlen(k2) + 1);
	st.renames++;
	return 0;
}
