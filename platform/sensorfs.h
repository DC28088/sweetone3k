#pragma once
#include <stdint.h>

/*
 * The files the ADSP's sensors PD (and root PD) ask the AP for over reverse FastRPC (apps_std), served from memory:
 *   /vendor/etc/sensors/X                            payload "s/X"  (read-only; the phone's own vendor files, local/)
 *   /vendor/lib/rfsa/adsp, /vendor/dsp, /usr/lib/qcom/adsp, /dsp, and relative names (ADSP_LIBRARY_PATH)
 *                                                    payload "d/X"  (read-only DSP libraries)
 *   /sys/devices/soc0/X                              fixed values   (hw_platform SWEET, soc_id 365, ...; ios-sweet)
 *   /persist/sensors/X, /mnt/vendor/persist/sensors/X  RAM          (writable; the registry is rebuilt every boot)
 * Everything else: ENOENT. Error codes are errno values (the DSP's apps_std passes them through).
 */

#define SFS_ENOENT	2
#define SFS_EBADF	9
#define SFS_ENOMEM	12
#define SFS_EACCES	13
#define SFS_EEXIST	17
#define SFS_ENOTDIR	20
#define SFS_EISDIR	21
#define SFS_EINVAL	22
#define SFS_EMFILE	24
#define SFS_EROFS	30
#define SFS_ENAMETOOLONG 36

void sfs_init(const uint8_t *payload);
int sfs_open(const char *path, const char *mode, uint32_t *fd);	/* fd >= 1 */
int sfs_close(uint32_t fd);
int sfs_read(uint32_t fd, void *buf, uint32_t len, uint32_t *got, int *eof);
int sfs_gets(uint32_t fd, char *buf, uint32_t len, int *eof);
int sfs_write(uint32_t fd, const void *buf, uint32_t len, uint32_t *put);
int sfs_seek(uint32_t fd, int32_t off, uint32_t whence);
int sfs_tell(uint32_t fd, uint32_t *pos);
int sfs_len(uint32_t fd, uint64_t *len);
int sfs_eof(uint32_t fd, int *eof);
int sfs_stat(const char *path, uint64_t *size, uint32_t *mode);	/* mode: 0100444 file, 040755 dir */
int sfs_opendir(const char *path, uint64_t *dh);
int sfs_readdir(uint64_t dh, char *name, uint32_t cap, int *eof);
int sfs_closedir(uint64_t dh);
int sfs_mkdir(const char *path);
int sfs_remove(const char *path);
int sfs_rename(const char *from, const char *to);

struct sfs_stats {
	uint32_t opens, open_fail, reads, read_bytes, writes, write_bytes, renames, removes, mkdirs;
	uint32_t persist_files, persist_bytes, pool_used, pool_size;
	uint32_t n_missing;
	char missing[16][80];		/* first paths not found (deduplicated) */
};
const struct sfs_stats *sfs_stats(void);
