#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>
#include <sys/time.h>

#include "bionic.h"
#include "log.h"
#include "plat.h"
#include "prof.h"
#include "so_util.h"
#include "watchdog.h"

static void fix_mutex(pthread_mutex_t *m) {
	if (!m)
		return;
	int *word = (int *)m;
	int value = __atomic_load_n(word, __ATOMIC_ACQUIRE);
	int native;
	switch (value) {
	case 0: native = -1; break;
	case 0x4000: native = -2; break;
	case 0x8000: native = -3; break;
	default: return;
	}
	__atomic_compare_exchange_n(word, &value, native, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void fix_cond(pthread_cond_t *c) {
	if (c) {
		int initial = 0;
		__atomic_compare_exchange_n((int *)c, &initial, -1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
	}
}

static int je_pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) {
	return pthread_mutex_init(m, a);
}

static int je_pthread_mutex_destroy(pthread_mutex_t *m) {
	int v = *(int *)m;
	if (v != 0 && v != 0x4000 && v != 0x8000)
		return pthread_mutex_destroy(m);
	return 0;
}

/* The game thread's lock waits are measured for the profiler. */
int je_pthread_mutex_lock(pthread_mutex_t *m) {
	void *lr = __builtin_return_address(0);
	fix_mutex(m);
	if (prof_track_locks()) {
		int r = pthread_mutex_trylock(m);
		if (r == EBUSY) {
			int here = 0;
			uint64_t t0 = plat_time_us();
			r = pthread_mutex_lock(m);
			uint64_t t1 = plat_time_us();
			prof_lock_wait(lr, &here, (uint32_t)(t1 - t0));
			return r;
		}
		if (r == 0)
			return 0;
	}
	return pthread_mutex_lock(m);
}

int je_pthread_mutex_unlock(pthread_mutex_t *m) {
	fix_mutex(m);
	return pthread_mutex_unlock(m);
}

static int je_pthread_mutex_trylock(pthread_mutex_t *m) {
	fix_mutex(m);
	return pthread_mutex_trylock(m);
}

static int je_pthread_mutexattr_init(pthread_mutexattr_t *a) {
	return pthread_mutexattr_init(a);
}

static int je_pthread_mutexattr_destroy(pthread_mutexattr_t *a) {
	return pthread_mutexattr_destroy(a);
}

static int je_pthread_mutexattr_settype(pthread_mutexattr_t *a, int type) {
	return pthread_mutexattr_settype(a, type);
}

static int je_pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) {
	(void)a;
	return pthread_cond_init(c, NULL);
}

static int je_pthread_cond_destroy(pthread_cond_t *c) {
	if (*(int *)c)
		return pthread_cond_destroy(c);
	return 0;
}

static int je_pthread_cond_signal(pthread_cond_t *c) {
	fix_cond(c);
	return pthread_cond_signal(c);
}

static int je_pthread_cond_broadcast(pthread_cond_t *c) {
	fix_cond(c);
	return pthread_cond_broadcast(c);
}

static int je_pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
	fix_cond(c);
	fix_mutex(m);
	return pthread_cond_wait(c, m);
}

static int je_pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *t) {
	fix_cond(c);
	fix_mutex(m);
	int r = pthread_cond_timedwait(c, m, t);
	return r == 116 ? 110 : r;   /* ETIMEDOUT as bionic numbers it */
}

static int je_pthread_cond_timedwait_relative_np(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *rel) {
	struct timeval now;
	gettimeofday(&now, NULL);
	struct timespec abs;
	abs.tv_sec = now.tv_sec + rel->tv_sec;
	abs.tv_nsec = now.tv_usec * 1000 + rel->tv_nsec;
	if (abs.tv_nsec >= 1000000000) {
		abs.tv_sec++;
		abs.tv_nsec -= 1000000000;
	}
	return je_pthread_cond_timedwait(c, m, &abs);
}

static int je_pthread_attr_init(pthread_attr_t *a) {
	int r = pthread_attr_init(a);
	pthread_attr_setstacksize(a, 0x100000);
	return r;
}

static int je_pthread_attr_destroy(pthread_attr_t *a) {
	return pthread_attr_destroy(a);
}

static int je_pthread_attr_setdetachstate(pthread_attr_t *a, int state) {
	/* bionic: 0 joinable, 1 detached; pthread-embedded has them the other way */
	return pthread_attr_setdetachstate(a, state == 1 ? PTHREAD_CREATE_DETACHED : PTHREAD_CREATE_JOINABLE);
}

static int je_pthread_attr_setstacksize(pthread_attr_t *a, size_t size) {
	if (size < 0x40000)
		size = 0x40000;
	return pthread_attr_setstacksize(a, size);
}

typedef struct {
	void *(*entry)(void *);
	void *arg;
	int id;
} thread_start_t;

static volatile int thread_count;

static void *thread_tramp(void *p) {
	thread_start_t s = *(thread_start_t *)p;
	free(p);
	log_printf("[thread] #%d running (entry %p, thid 0x%x)", s.id, s.entry, plat_thread_id());
	void *r = s.entry(s.arg);
	log_printf("[thread] #%d exited", s.id);
	return r;
}

static int je_pthread_create(pthread_t *t, const pthread_attr_t *attr, void *(*entry)(void *), void *arg) {
	thread_start_t *s = malloc(sizeof(*s));
	s->entry = entry;
	s->arg = arg;
	s->id = __sync_add_and_fetch(&thread_count, 1);
	so_module_t *m = so_find_by_addr((uintptr_t)entry);
	log_printf("[thread] create #%d entry %s+0x%x", s->id, m ? m->name : "?",
	           (unsigned)((uintptr_t)entry - (m ? m->base : 0)));
	int r;
	if (!attr) {
		pthread_attr_t a;
		pthread_attr_init(&a);
		pthread_attr_setstacksize(&a, 0x100000);
		r = pthread_create(t, &a, thread_tramp, s);
		pthread_attr_destroy(&a);
	} else {
		r = pthread_create(t, attr, thread_tramp, s);
	}
	if (r) {
		log_printf("[thread] create #%d FAILED %d", s->id, r);
		free(s);
		return r;
	}
	return 0;
}

static int je_pthread_setname_np(pthread_t t, const char *name) {
	if (!name) {
		log_printf("[thread] name: %s", "?");
		return 0;
	}
	log_printf("[thread] name: %s", name);
	if (pthread_equal(t, pthread_self()))
		wd_name_thread(plat_thread_id(), name);
	return 0;
}

static int je_pthread_getschedparam(pthread_t t, int *policy, int *param) {
	(void)t;
	if (policy)
		*policy = 0;
	if (param)
		*param = 0;
	return 0;
}

static int je_pthread_setschedparam(void) {
	return 0;
}

static int je_pthread_once(volatile int *once, void (*fn)(void)) {
	__sync_synchronize();
	if (*once == 2)
		return 0;
	if (__sync_bool_compare_and_swap(once, 0, 1)) {
		fn();
		__sync_synchronize();
		*once = 2;
	} else {
		while (__sync_synchronize(), *once != 2)
			plat_sleep_us(100);
	}
	return 0;
}

static int je_pthread_key_create(pthread_key_t *k, void (*dtor)(void *)) {
	return pthread_key_create(k, dtor);
}

static int je_sched_get_priority_max(int p) {
	(void)p;
	return 99;
}

static int je_sched_get_priority_min(int p) {
	(void)p;
	return 1;
}

static int je_sched_yield(void) {
	plat_sleep_us(0);
	return 0;
}

static int je_setpriority(int a, int b, int c) {
	(void)a; (void)b; (void)c;
	return 0;
}

const so_override_t bionic_pthread_overrides[] = {
#include "tables/pthread.inc"
};
const int bionic_pthread_override_count = sizeof(bionic_pthread_overrides) / sizeof(bionic_pthread_overrides[0]);
