/*
 * Bionic (Android) pthread ABI -> VitaSDK (pthread-embedded) wrappers.
 *
 * Bionic objects are small fixed-size structs living inside the game's own
 * memory. We keep a pointer to a real VitaSDK object in the first word and
 * create it lazily, because Android's static initialisers are plain zeroes
 * (PTHREAD_MUTEX_INITIALIZER == 0, recursive == 0x4000, errorcheck == 0x8000).
 */
#include <pthread.h>
#include <semaphore.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>

#include "util.h"

#define BIONIC_ETIMEDOUT 110
#define BIONIC_EBUSY     16

static int conv_err(int r) {
	if (r == ETIMEDOUT) return BIONIC_ETIMEDOUT;
	return r;
}

/* Global lock used only while lazily creating objects. */
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---------------------------------------------------------------- mutex -- */

typedef struct { int value; } bionic_mutex_t;   /* 4 bytes */
typedef struct { int type; } bionic_mutexattr_t; /* 4 bytes, type in low bits */

#define BIONIC_MUTEX_RECURSIVE_INIT  0x4000
#define BIONIC_MUTEX_ERRORCHECK_INIT 0x8000

static int is_static_init(int v) {
	return v == 0 || v == BIONIC_MUTEX_RECURSIVE_INIT || v == BIONIC_MUTEX_ERRORCHECK_INIT;
}

static pthread_mutex_t *mutex_create(int type) {
	pthread_mutex_t *m = calloc(1, sizeof(pthread_mutex_t));
	pthread_mutexattr_t attr;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, type);
	pthread_mutex_init(m, &attr);
	pthread_mutexattr_destroy(&attr);
	return m;
}

static pthread_mutex_t *mutex_get(bionic_mutex_t *bm) {
	int v = __atomic_load_n(&bm->value, __ATOMIC_ACQUIRE);
	if (!is_static_init(v))
		return (pthread_mutex_t *)v;
	pthread_mutex_lock(&init_lock);
	v = bm->value;
	if (is_static_init(v)) {
		int type = PTHREAD_MUTEX_NORMAL;
		if (v == BIONIC_MUTEX_RECURSIVE_INIT) type = PTHREAD_MUTEX_RECURSIVE;
		else if (v == BIONIC_MUTEX_ERRORCHECK_INIT) type = PTHREAD_MUTEX_ERRORCHECK;
		v = (int)mutex_create(type);
		__atomic_store_n(&bm->value, v, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&init_lock);
	return (pthread_mutex_t *)v;
}

int b_pthread_mutexattr_init(bionic_mutexattr_t *a) { a->type = PTHREAD_MUTEX_NORMAL; return 0; }
int b_pthread_mutexattr_destroy(bionic_mutexattr_t *a) { (void)a; return 0; }
int b_pthread_mutexattr_settype(bionic_mutexattr_t *a, int type) {
	/* bionic: NORMAL 0, RECURSIVE 1, ERRORCHECK 2 */
	switch (type) {
	case 1: a->type = PTHREAD_MUTEX_RECURSIVE; break;
	case 2: a->type = PTHREAD_MUTEX_ERRORCHECK; break;
	default: a->type = PTHREAD_MUTEX_NORMAL; break;
	}
	return 0;
}

int b_pthread_mutex_init(bionic_mutex_t *bm, const bionic_mutexattr_t *a) {
	bm->value = (int)mutex_create(a ? a->type : PTHREAD_MUTEX_NORMAL);
	return 0;
}
int b_pthread_mutex_destroy(bionic_mutex_t *bm) {
	if (!is_static_init(bm->value)) {
		pthread_mutex_t *m = (pthread_mutex_t *)bm->value;
		pthread_mutex_destroy(m);
		free(m);
	}
	bm->value = 0;
	return 0;
}
int b_pthread_mutex_lock(bionic_mutex_t *bm) { return conv_err(pthread_mutex_lock(mutex_get(bm))); }
int b_pthread_mutex_unlock(bionic_mutex_t *bm) { return conv_err(pthread_mutex_unlock(mutex_get(bm))); }
int b_pthread_mutex_trylock(bionic_mutex_t *bm) {
	int r = pthread_mutex_trylock(mutex_get(bm));
	return r ? BIONIC_EBUSY : 0;
}

/* ----------------------------------------------------------------- cond -- */

typedef struct { int value; } bionic_cond_t;

static pthread_cond_t *cond_get(bionic_cond_t *bc) {
	int v = __atomic_load_n(&bc->value, __ATOMIC_ACQUIRE);
	if (v)
		return (pthread_cond_t *)v;
	pthread_mutex_lock(&init_lock);
	if (!bc->value) {
		pthread_cond_t *c = calloc(1, sizeof(pthread_cond_t));
		pthread_cond_init(c, NULL);
		__atomic_store_n(&bc->value, (int)c, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&init_lock);
	return (pthread_cond_t *)bc->value;
}

int b_pthread_condattr_init(void *a) { (void)a; return 0; }
int b_pthread_condattr_destroy(void *a) { (void)a; return 0; }
int b_pthread_cond_init(bionic_cond_t *bc, const void *a) {
	(void)a;
	pthread_cond_t *c = calloc(1, sizeof(pthread_cond_t));
	pthread_cond_init(c, NULL);
	bc->value = (int)c;
	return 0;
}
int b_pthread_cond_destroy(bionic_cond_t *bc) {
	if (bc->value) {
		pthread_cond_t *c = (pthread_cond_t *)bc->value;
		pthread_cond_destroy(c);
		free(c);
	}
	bc->value = 0;
	return 0;
}
int b_pthread_cond_signal(bionic_cond_t *bc) { return pthread_cond_signal(cond_get(bc)); }
int b_pthread_cond_broadcast(bionic_cond_t *bc) { return pthread_cond_broadcast(cond_get(bc)); }
int b_pthread_cond_wait(bionic_cond_t *bc, bionic_mutex_t *bm) {
	return conv_err(pthread_cond_wait(cond_get(bc), mutex_get(bm)));
}
int b_pthread_cond_timedwait(bionic_cond_t *bc, bionic_mutex_t *bm, const struct timespec *abstime) {
	return conv_err(pthread_cond_timedwait(cond_get(bc), mutex_get(bm), abstime));
}
/* Android-only: abstime is based on CLOCK_MONOTONIC. Convert to realtime. */
int b_pthread_cond_timedwait_monotonic(bionic_cond_t *bc, bionic_mutex_t *bm, const struct timespec *abstime) {
	uint64_t now_mono = sceKernelGetProcessTimeWide(); /* microseconds */
	int64_t target = (int64_t)abstime->tv_sec * 1000000LL + abstime->tv_nsec / 1000;
	int64_t delta = target - (int64_t)now_mono;
	if (delta < 0) delta = 0;
	struct timespec rt;
	clock_gettime(CLOCK_REALTIME, &rt);
	int64_t rt_us = (int64_t)rt.tv_sec * 1000000LL + rt.tv_nsec / 1000 + delta;
	rt.tv_sec = rt_us / 1000000LL;
	rt.tv_nsec = (rt_us % 1000000LL) * 1000;
	return conv_err(pthread_cond_timedwait(cond_get(bc), mutex_get(bm), &rt));
}

/* --------------------------------------------------------------- rwlock -- */

typedef struct { int value; int pad[9]; } bionic_rwlock_t; /* 40 bytes */

static pthread_rwlock_t *rw_get(bionic_rwlock_t *b) {
	int v = __atomic_load_n(&b->value, __ATOMIC_ACQUIRE);
	if (v)
		return (pthread_rwlock_t *)v;
	pthread_mutex_lock(&init_lock);
	if (!b->value) {
		pthread_rwlock_t *l = calloc(1, sizeof(pthread_rwlock_t));
		pthread_rwlock_init(l, NULL);
		__atomic_store_n(&b->value, (int)l, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&init_lock);
	return (pthread_rwlock_t *)b->value;
}
int b_pthread_rwlock_init(bionic_rwlock_t *b, const void *a) {
	(void)a;
	pthread_rwlock_t *l = calloc(1, sizeof(pthread_rwlock_t));
	pthread_rwlock_init(l, NULL);
	b->value = (int)l;
	return 0;
}
int b_pthread_rwlock_destroy(bionic_rwlock_t *b) {
	if (b->value) {
		pthread_rwlock_destroy((pthread_rwlock_t *)b->value);
		free((void *)b->value);
	}
	b->value = 0;
	return 0;
}
int b_pthread_rwlock_rdlock(bionic_rwlock_t *b) { return pthread_rwlock_rdlock(rw_get(b)); }
int b_pthread_rwlock_wrlock(bionic_rwlock_t *b) { return pthread_rwlock_wrlock(rw_get(b)); }
int b_pthread_rwlock_unlock(bionic_rwlock_t *b) { return pthread_rwlock_unlock(rw_get(b)); }

/* ----------------------------------------------------------------- once -- */

int b_pthread_once(volatile int *once, void (*fn)(void)) {
	/* 0 = not run, 1 = running, 2 = done */
	if (__atomic_load_n(once, __ATOMIC_ACQUIRE) == 2)
		return 0;
	int expected = 0;
	if (__atomic_compare_exchange_n(once, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		fn();
		__atomic_store_n(once, 2, __ATOMIC_RELEASE);
		return 0;
	}
	while (__atomic_load_n(once, __ATOMIC_ACQUIRE) != 2)
		sceKernelDelayThread(100);
	return 0;
}

/* ------------------------------------------------------ attr & create -- */

typedef struct {
	uint32_t flags;
	void *stack_base;
	size_t stack_size;
	size_t guard_size;
	int32_t sched_policy;
	int32_t sched_priority;
} bionic_attr_t; /* 24 bytes */

#define BIONIC_ATTR_FLAG_DETACHED 1
#define DEFAULT_STACK (512 * 1024)

int b_pthread_attr_init(bionic_attr_t *a) {
	memset(a, 0, sizeof(*a));
	a->stack_size = DEFAULT_STACK;
	return 0;
}
int b_pthread_attr_destroy(bionic_attr_t *a) { (void)a; return 0; }
int b_pthread_attr_setstacksize(bionic_attr_t *a, size_t s) { a->stack_size = s; return 0; }
int b_pthread_attr_setdetachstate(bionic_attr_t *a, int st) {
	if (st) a->flags |= BIONIC_ATTR_FLAG_DETACHED;
	else a->flags &= ~BIONIC_ATTR_FLAG_DETACHED;
	return 0;
}

int b_pthread_create(pthread_t *thread, const bionic_attr_t *battr, void *(*entry)(void *), void *arg) {
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	size_t stack = DEFAULT_STACK;
	if (battr && battr->stack_size)
		stack = battr->stack_size;
	if (stack < 256 * 1024)
		stack = 256 * 1024;
	pthread_attr_setstacksize(&attr, stack);
	if (battr && (battr->flags & BIONIC_ATTR_FLAG_DETACHED))
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	int r = pthread_create(thread, &attr, entry, arg);
	pthread_attr_destroy(&attr);
	if (r)
		L("pthread_create failed: %d (stack %u)", r, (unsigned)stack);
	return r;
}

int b_pthread_equal(pthread_t a, pthread_t b) { return a == b; }
int b_pthread_kill(pthread_t t, int sig) { (void)t; (void)sig; return 0; }
int b_pthread_setname_np(pthread_t t, const char *n) { (void)t; (void)n; return 0; }
int b_pthread_getschedparam(pthread_t t, int *policy, void *param) {
	(void)t;
	if (policy) *policy = 0;
	if (param) *(int *)param = 0;
	return 0;
}
int b_pthread_setschedparam(pthread_t t, int policy, const void *param) {
	(void)t; (void)policy; (void)param;
	return 0;
}

/* ------------------------------------------------------------------ sem -- */

/* bionic sem_t is 4 bytes; a VitaSDK sem_t is a pointer, so it fits. */
int b_sem_init(sem_t *s, int pshared, unsigned int value) { (void)pshared; return sem_init(s, 0, value); }
int b_sem_timedwait(sem_t *s, const struct timespec *abstime) {
	int r = sem_timedwait(s, abstime);
	if (r < 0 && errno == ETIMEDOUT)
		errno = BIONIC_ETIMEDOUT;
	return r;
}
