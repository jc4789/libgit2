#ifndef REFTABLE_SYSTEM_H
#define REFTABLE_SYSTEM_H

/*
 * This header defines the platform-specific bits required to compile the
 * reftable library. It should provide an environment that bridges over the
 * gaps between POSIX and your system, as well as the zlib interfaces. This
 * header is expected to be changed by the individual project.
 */

#include "fs_path.h"
#include "map.h"
#include "posix.h"
#include "util.h"
#include <zlib.h>

/*
 * The library reaches files through libgit2's p_ layer (posix.h), which each
 * platform implements, and waits with reftable_sleep_ms.
 */
#ifdef GIT_NOCTURNE
GIT_INLINE(void) reftable_sleep_ms(int ms)
{
	n_sleep_until(n_clock_monotonic() + (uint64_t)ms * KABI_NS_PER_MS);
}
#else
#  define reftable_sleep_ms(ms) p_poll(NULL, 0, ms)
#endif

#define REFTABLE_ALLOW_BANNED_ALLOCATORS

#define inline GIT_INLINE_KEYWORD

#endif
