#pragma once

// gow3 (A352): real mutexes. UAM's header made them no-ops (its command line tool compiles one shader per
// process), but the game compiles on several threads at once and Mesa shares the GLSL types (glsl_type::hash_mutex)
// and the built-in functions (builtins_lock) between compiles: the locking Mesa itself relies on for that.

#include <pthread.h>

typedef pthread_mutex_t mtx_t;

enum { mtx_plain = 0, mtx_recursive = 1, mtx_timed = 2 };
enum { thrd_success = 0, thrd_busy = 1, thrd_error = 2 };

#define _MTX_INITIALIZER_NP PTHREAD_MUTEX_INITIALIZER

static inline int mtx_init(mtx_t *m, int type)
{
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	if (type & mtx_recursive)
		pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	const int r = pthread_mutex_init(m, &attr);
	pthread_mutexattr_destroy(&attr);
	return r ? thrd_error : thrd_success;
}

static inline void mtx_destroy(mtx_t *m)
{
	pthread_mutex_destroy(m);
}

static inline int mtx_lock(mtx_t *m)
{
	return pthread_mutex_lock(m) ? thrd_error : thrd_success;
}

static inline int mtx_unlock(mtx_t *m)
{
	return pthread_mutex_unlock(m) ? thrd_error : thrd_success;
}
