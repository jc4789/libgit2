/*
 * Copyright (C) the libgit2 contributors. All rights reserved.
 * Copyright (C) Nocturne contributors.
 *
 * This file is part of libgit2, distributed under the GNU GPL v2 with
 * a Linking Exception. For full terms see the included COPYING file.
 */
#ifndef INCLUDE_nocturne_nocturne_compat_h__
#define INCLUDE_nocturne_nocturne_compat_h__

/*
 * Nocturne の上の libgit2 の p_ の層（posix.h）の型と定数。Nocturne の C のライブラリーは ISO C とネイティブの呼び出しで、
 * 記述子も mode も POSIX の見出しも持たないので、win32 の層と同じく、層が自分でそれを名付ける。呼び出しは
 * nocturne/posix.h にある。
 */

#include <stdbit.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* errno の名前。Nocturne の errno は core.NLIB の結果コードの種類（enum n_error）と一つの空間なので（c.NLIB の
 * errno.h）、libgit2 が見分ける名前をその種類に付ける。ENOTDIR と EISDIR は、どちらも項の型が操作に合わないこと。 */
#include <nocturne/core/result.h>
#define ENOENT       N_ERR_NOT_FOUND
#define EEXIST       N_ERR_EXISTS
#define EACCES       N_ERR_DENIED
#define EPERM        N_ERR_DENIED
#define ENOMEM       N_ERR_NO_MEMORY
#define EINVAL       N_ERR_INVALID
#define ENOTDIR      N_ERR_WRONG_TYPE
#define EISDIR       N_ERR_WRONG_TYPE
#define EBADF        N_ERR_NO_HANDLE
#define EBUSY        N_ERR_BUSY
#define EAGAIN       N_ERR_NOT_READY
#define EWOULDBLOCK  N_ERR_NOT_READY
#define EPIPE        N_ERR_CLOSED
#define ETIMEDOUT    N_ERR_TIMEOUT
#define ENAMETOOLONG N_ERR_TOO_LARGE
#define ENOTEMPTY    N_ERR_NOT_EMPTY
#define EIO          N_ERR_IO
#define ENOSYS       N_ERR_UNSUPPORTED
#define ENOSPC       N_ERR_NO_SPACE
/* Nocturne の呼び出しは途中で割り込まれない：EINTR はどの種類とも等しくない。 */
#define EINTR        (-1)

/* ASCII の大小を問わない比較は、libgit2 自身の実装（util.c）を使う。 */
extern int git__strcasecmp(const char *a, const char *b);
extern int git__strncasecmp(const char *a, const char *b, size_t sz);
#define strcasecmp git__strcasecmp
#define strncasecmp git__strncasecmp

typedef ptrdiff_t ssize_t;
#define SSIZE_MAX PTRDIFF_MAX

typedef unsigned int mode_t;
typedef uint64_t ino_t; /* struct p_stat's st_ino */
typedef uint64_t dev_t; /* struct p_stat's st_dev */

struct p_timeval {
	time_t tv_sec;
	long tv_usec;
};

/* p_stat が返す C: の項（struct n_entry から）。 */
struct p_stat {
	dev_t st_dev;      /* 1：ドライブは C: だけ */
	ino_t st_ino;      /* 項の id。動かしても変わらない */
	mode_t st_mode;
	uint32_t st_nlink;
	uint32_t st_uid;   /* 名前の所有者の利用者（0 はシステム） */
	uint32_t st_gid;
	uint64_t st_rdev;
	int64_t st_size;
	struct timespec st_atim;
	struct timespec st_mtim;
	struct timespec st_ctim;
#define st_atime st_atim.tv_sec
#define st_mtime st_mtim.tv_sec
#define st_ctime st_ctim.tv_sec
#define st_atime_nsec st_atim.tv_nsec
#define st_mtime_nsec st_mtim.tv_nsec
#define st_ctime_nsec st_ctim.tv_nsec
};

#define stat p_stat

#define S_IFMT  0170000
#define S_IFDIR 0040000
#define S_IFREG 0100000
#define S_IFLNK 0120000
#define S_IFIFO 0010000
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)

/* p_open の旗。posix.c が N_DOCUMENT_ACCESS_* に対応させる。 */
#define O_RDONLY  0x0000
#define O_WRONLY  0x0001
#define O_RDWR    0x0002
#define O_ACCMODE 0x0003
#define O_CREAT   0x0040
#define O_EXCL    0x0080
#define O_TRUNC   0x0200
#define O_APPEND  0x0400

/* big-endian（"network"）の順。Git の pack、index、graph のファイルの順で、ほかの層はこの名を socket の見出しから取る。 */
#if __STDC_ENDIAN_NATIVE__ == __STDC_ENDIAN_BIG__
static inline uint32_t htonl(uint32_t x) { return x; }
static inline uint16_t htons(uint16_t x) { return x; }
#else
static inline uint32_t htonl(uint32_t x) {
	return (uint32_t)(x >> 24 | (x >> 8 & 0xff00u) | (x << 8 & 0xff0000u) | x << 24);
}
static inline uint16_t htons(uint16_t x) { return (uint16_t)(x >> 8 | x << 8); }
#endif
#define ntohl(x) htonl(x)
#define ntohs(x) htons(x)

#define GIT_LIBGIT2_CALL
#define GIT_SYSTEM_CALL

#endif
