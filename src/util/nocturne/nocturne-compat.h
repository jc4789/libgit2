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
 * The types and constants of libgit2's p_ layer (posix.h) on Nocturne, whose
 * C library is ISO C and the native calls: it has no descriptors, file
 * modes or POSIX headers, so the layer names them for itself as the win32
 * layer does. The calls are in nocturne/posix.h.
 */

#include <stddef.h>
#include <stdint.h>
#include <time.h>

typedef ptrdiff_t ssize_t;
#define SSIZE_MAX PTRDIFF_MAX

typedef unsigned int mode_t;
typedef uint64_t ino_t; /* struct p_stat's st_ino */
typedef uint64_t dev_t; /* struct p_stat's st_dev */

struct p_timeval {
	time_t tv_sec;
	long tv_usec;
};

/* An entry of C: as p_stat gives it (struct kabi_entry). */
struct p_stat {
	dev_t st_dev;      /* 1: C: is the only drive */
	ino_t st_ino;      /* the entry's id, which stays with it when it moves */
	mode_t st_mode;
	uint32_t st_nlink;
	uint32_t st_uid;   /* the user the name belongs to (0: the system) */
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

/* p_open's flags, mapped to KABI_DOCUMENT_* (posix.c). */
#define O_RDONLY  0x0000
#define O_WRONLY  0x0001
#define O_RDWR    0x0002
#define O_ACCMODE 0x0003
#define O_CREAT   0x0040
#define O_EXCL    0x0080
#define O_TRUNC   0x0200
#define O_APPEND  0x0400

/* Big-endian ("network") order, that of Git's pack, index and graph files: the other layers
   take these names from their socket headers. */
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
static inline uint32_t htonl(uint32_t x) { return x; }
static inline uint16_t htons(uint16_t x) { return x; }
#else
static inline uint32_t htonl(uint32_t x) { return __builtin_bswap32(x); }
static inline uint16_t htons(uint16_t x) { return __builtin_bswap16(x); }
#endif
#define ntohl(x) htonl(x)
#define ntohs(x) htons(x)

#define GIT_LIBGIT2_CALL
#define GIT_SYSTEM_CALL

#endif
