/*
 * Copyright (C) the libgit2 contributors. All rights reserved.
 * Copyright (C) Nocturne contributors.
 *
 * This file is part of libgit2, distributed under the GNU GPL v2 with
 * a Linking Exception. For full terms see the included COPYING file.
 */

#include "git2_util.h"

#if defined(GIT_THREADS)

/* The git_thread the calling thread runs, for git_thread_exit. */
static thread_local git_thread *current_thread;

static int thread_start(void *arg)
{
	git_thread *thread = arg;

	current_thread = thread;
	thread->result = thread->proc(thread->param);
	return 0;
}

int git_thread_create(git_thread *thread, void *(*start_routine)(void *), void *arg)
{
	thread->result = NULL;
	thread->proc = start_routine;
	thread->param = arg;
	return thrd_create(&thread->thread, thread_start, thread) == thrd_success ? 0 : -1;
}

int git_thread_join(git_thread *thread, void **value_ptr)
{
	if (thrd_join(thread->thread, NULL) != thrd_success)
		return -1;
	if (value_ptr)
		*value_ptr = thread->result;
	return 0;
}

size_t git_thread_currentid(void)
{
	return (size_t)thread_id();
}

void git_thread_exit(void *value)
{
	GIT_ASSERT_WITH_RETVAL(current_thread, );
	current_thread->result = value;
	thrd_exit(0);
}

int git_rwlock_init(git_rwlock *lock)
{
	memset(lock, 0, sizeof(*lock));
	if (mtx_init(&lock->lock, mtx_plain) != thrd_success)
		return -1;
	if (cnd_init(&lock->changed) != thrd_success) {
		mtx_destroy(&lock->lock);
		return -1;
	}
	return 0;
}

int git_rwlock_rdlock(git_rwlock *lock)
{
	if (mtx_lock(&lock->lock) != thrd_success)
		return -1;
	while (lock->writer || lock->writers_waiting)
		cnd_wait(&lock->changed, &lock->lock);
	lock->readers++;
	mtx_unlock(&lock->lock);
	return 0;
}

int git_rwlock_rdunlock(git_rwlock *lock)
{
	if (mtx_lock(&lock->lock) != thrd_success)
		return -1;
	if (--lock->readers == 0)
		cnd_broadcast(&lock->changed);
	mtx_unlock(&lock->lock);
	return 0;
}

int git_rwlock_wrlock(git_rwlock *lock)
{
	if (mtx_lock(&lock->lock) != thrd_success)
		return -1;
	lock->writers_waiting++;
	while (lock->writer || lock->readers)
		cnd_wait(&lock->changed, &lock->lock);
	lock->writers_waiting--;
	lock->writer = true;
	mtx_unlock(&lock->lock);
	return 0;
}

int git_rwlock_wrunlock(git_rwlock *lock)
{
	if (mtx_lock(&lock->lock) != thrd_success)
		return -1;
	lock->writer = false;
	cnd_broadcast(&lock->changed);
	mtx_unlock(&lock->lock);
	return 0;
}

int git_rwlock_free(git_rwlock *lock)
{
	cnd_destroy(&lock->changed);
	mtx_destroy(&lock->lock);
	return 0;
}

#endif
