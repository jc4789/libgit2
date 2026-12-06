/*
 * Copyright (C) the libgit2 contributors. All rights reserved.
 * Copyright (C) Nocturne contributors.
 *
 * This file is part of libgit2, distributed under the GNU GPL v2 with
 * a Linking Exception. For full terms see the included COPYING file.
 */
#ifndef INCLUDE_nocturne_posix_h__
#define INCLUDE_nocturne_posix_h__

/*
 * Nocturne の上の libgit2 のファイルの層（現行 64 bit ネイティブ ABI：core/store.h）。
 * git_file は開いたファイルの表の項で、この層が 64 bit n_handle と現在位置を持つ。
 */

#include "git2_util.h"
#include "../posix.h"

#include <stdarg.h>
#include <stdbool.h>
#include <time.h>
#include <nocturne/core.h>

struct net_stream;
typedef struct net_stream *GIT_SOCKET;
#define INVALID_SOCKET NULL

struct git_nocturne_entry {
	char name[256];
	uint64_t id;
	uint64_t size;
	int64_t modified_sec;
	int64_t modified_nsec;
	bool is_dir;
};

extern off64_t p_lseek(git_file fd, off64_t offset, int whence);
extern int p_close(git_file fd);
extern int p_fstat(git_file fd, struct stat *buf);
extern int p_lstat(const char *path, struct stat *buf);
extern int p_stat(const char *path, struct stat *buf);
#define p_lstat_posixly(p, b) p_lstat(p, b)

extern int p_utimes(const char *path, const struct p_timeval times[2]);
extern int p_futimes(git_file fd, const struct p_timeval times[2]);

extern int p_readlink(const char *path, char *buf, size_t bufsiz);
extern int p_symlink(const char *target, const char *path);
extern int p_link(const char *target, const char *path);
extern int p_unlink(const char *path);
extern int p_mkdir(const char *path, mode_t mode);
extern int p_rmdir(const char *path);
extern int p_chdir(const char *path);
extern int p_chmod(const char *path, mode_t mode);
extern int p_access(const char *path, mode_t mode);
extern int p_ftruncate(git_file fd, off64_t size);
extern int p_fsync(git_file fd);
extern char *p_realpath(const char *path, char *resolved);

#define p_umask(m) ((mode_t)0)

#define p_vsnprintf(b, c, f, a) vsnprintf(b, c, f, a)
#define p_snprintf snprintf
#define p_localtime_r(c, r) localtime_r(c, r)
#define p_gmtime_r(c, r) gmtime_r(c, r)

extern int git_nocturne_failed(n_result result);
extern const char *git_nocturne_result_text(n_result result, char *buf, size_t size);
extern n_result git_nocturne_folder_list(const char *full, struct git_nocturne_entry **entries);
extern int git_nocturne_entry_info(const char *full, struct git_nocturne_entry *entry);
extern n_result git_nocturne_open_path(const char *path, uint64_t access, uint64_t open_flags,
                                       const char *create_type, n_handle *out);
extern n_result git_nocturne_query_path(n_handle h, char *buf, size_t cap, size_t *out_len);

extern n_handle git_nocturne_handle(git_file fd);
extern bool git_nocturne_reads_only(git_file fd);

#endif
