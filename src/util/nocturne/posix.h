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
 * Nocturne の上の libgit2 のファイルの層（Windows の win32/ にあたる）：C: の文書とフォルダー（nocturne.core の
 * document）の上の p_ の呼び出し。git_file は開いた文書の表の項で、この層が read、write、lseek が動かす位置を持つ
 * （posix.c）。Nocturne に mode とリンクは無い：文書は S_IFREG | 0644、フォルダーは S_IFDIR | 0755。
 */

#include "git2_util.h"
#include "../posix.h"

#include <stdarg.h>
#include <time.h>
#include <nocturne/core.h>

typedef int GIT_SOCKET; /* TCP の接続のハンドルの番号（streams/socket.c） */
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

/* mode は無い：消すものも無い。 */
#define p_umask(m) ((mode_t)0)

#define p_vsnprintf(b, c, f, a) vsnprintf(b, c, f, a)
#define p_snprintf snprintf
#define p_localtime_r(c, r) localtime_r(c, r)
#define p_gmtime_r(c, r) gmtime_r(c, r)

/* 失敗した Nocturne の呼び出しの errno：その結果コード N_ERR_*（errno.h の値と同じ）。-1 を返す。 */
extern int git_nocturne_failed(n_result result);
/* 結果コードの文を buf に NUL で終えて書き、buf を返す。 */
extern const char *git_nocturne_result_text(n_result result, char *buf, size_t size);
/* 完全なパス full のフォルダーの項の全部を git__calloc の領域に読んで *entries に置き、その数を返す（呼ぶ側が git__free
   で返す）。失敗は結果コードで、*entries は NULL。 */
extern n_result git_nocturne_folder_list(const char *full, struct n_entry **entries);
/* NUL で終わる完全なパス full の項の記録：0 か、errno つきの -1。 */
extern int git_nocturne_entry_info(const char *full, struct n_entry *entry);

/* fd の文書のハンドルの番号（無ければ -1、errno EBADF）と、p_open が読むだけに開いたか（map.c がそれをマップする）。 */
extern int32_t git_nocturne_handle(git_file fd);
extern bool git_nocturne_reads_only(git_file fd);

#endif
