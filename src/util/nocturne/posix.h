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
 * libgit2's file layer on Nocturne, as win32/ is on Windows: the p_ calls
 * over the documents and folders of C: (nocturne.h). A git_file is a
 * document's handle; this layer keeps the position that read, write and
 * lseek move (posix.c). Nocturne has no file modes, links or times to set:
 * a document is S_IFREG | 0644, a folder S_IFDIR | 0755.
 */

#include "git2_util.h"
#include "../posix.h"

#include <stdarg.h>
#include <time.h>
#include <nocturne.h>

typedef int GIT_SOCKET; /* a TCP connection's handle (streams/socket.c) */
#define INVALID_SOCKET -1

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

/* No modes: nothing to mask. */
#define p_umask(m) ((mode_t)0)

#define p_vsnprintf(b, c, f, a) vsnprintf(b, c, f, a)
#define p_snprintf snprintf
#define p_localtime_r(c, r) localtime_r(c, r)
#define p_gmtime_r(c, r) gmtime_r(c, r)

/* errno for a failed Nocturne call: its KABI_ERR_* code (errno.h names them). -1. */
extern int git_nocturne_failed(n_result result);

/* fd's document handle (-1, errno EBADF, for none), and whether p_open opened it only to read
   (map.c maps those). */
extern n_handle git_nocturne_handle(git_file fd);
extern bool git_nocturne_reads_only(git_file fd);

#endif
