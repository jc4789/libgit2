/*
 * Copyright (C) the libgit2 contributors. All rights reserved.
 * Copyright (C) Nocturne contributors.
 *
 * This file is part of libgit2, distributed under the GNU GPL v2 with
 * a Linking Exception. For full terms see the included COPYING file.
 */
#ifndef INCLUDE_nocturne_thread_h__
#define INCLUDE_nocturne_thread_h__

/* libgit2's threads on Nocturne: ISO C11 threads (threads.h). A zeroed mtx_t is an unlocked plain mutex and a
   zeroed cnd_t a condition nobody waits on, so a static one needs no init. */

#include <stdbool.h>
#include <threads.h>

typedef struct {
	thrd_t thread;
	void *(*proc)(void *);
	void *param;
	void *result;
} git_thread;

typedef mtx_t git_mutex;
typedef cnd_t git_cond;

/* Many readers or one writer; a waiting writer goes before readers that come after it. */
typedef struct {
	mtx_t lock;
	cnd_t changed;
	unsigned int readers;
	unsigned int writers_waiting;
	bool writer;
} git_rwlock;

#define GIT_RWLOCK_STATIC_INIT {0}

GIT_INLINE(int) git_threads_global_init(void) { return 0; }

int git_thread_create(git_thread *thread, void *(*start_routine)(void *), void *arg);
int git_thread_join(git_thread *thread, void **value_ptr);
size_t git_thread_currentid(void);
void git_thread_exit(void *value);

GIT_INLINE(int) git_mutex_init(git_mutex *mutex) { return mtx_init(mutex, mtx_plain) == thrd_success ? 0 : -1; }
GIT_INLINE(int) git_mutex_free(git_mutex *mutex) { mtx_destroy(mutex); return 0; }
GIT_INLINE(int) git_mutex_lock(git_mutex *mutex) { return mtx_lock(mutex) == thrd_success ? 0 : -1; }
GIT_INLINE(int) git_mutex_unlock(git_mutex *mutex) { return mtx_unlock(mutex) == thrd_success ? 0 : -1; }

GIT_INLINE(int) git_cond_init(git_cond *cond) { return cnd_init(cond) == thrd_success ? 0 : -1; }
GIT_INLINE(int) git_cond_free(git_cond *cond) { cnd_destroy(cond); return 0; }
GIT_INLINE(int) git_cond_wait(git_cond *cond, git_mutex *mutex) { return cnd_wait(cond, mutex) == thrd_success ? 0 : -1; }
GIT_INLINE(int) git_cond_signal(git_cond *cond) { return cnd_signal(cond) == thrd_success ? 0 : -1; }
GIT_INLINE(int) git_cond_broadcast(git_cond *cond) { return cnd_broadcast(cond) == thrd_success ? 0 : -1; }

int git_rwlock_init(git_rwlock *lock);
int git_rwlock_rdlock(git_rwlock *lock);
int git_rwlock_rdunlock(git_rwlock *lock);
int git_rwlock_wrlock(git_rwlock *lock);
int git_rwlock_wrunlock(git_rwlock *lock);
int git_rwlock_free(git_rwlock *lock);

#endif
