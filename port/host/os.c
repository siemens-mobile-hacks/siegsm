/* SPDX-License-Identifier: MIT */
/*
 * The reference port of siegsm/port/os.h for a POSIX host. There are no interrupts on the
 * host, so the critical section is one process-wide mutex (not nestable): it serialises the
 * host's fake interrupt handlers against the code that masks them.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdalign.h>
#include <time.h>

#include <siegsm/port/os.h>

static_assert(sizeof(pthread_mutex_t) <= SIEGSM_OS_OPAQUE_SIZE, "pthread_mutex_t does not fit");
static_assert(alignof(pthread_mutex_t) <= SIEGSM_OS_OPAQUE_ALIGN, "pthread_mutex_t alignment");
static_assert(sizeof(sem_t) <= SIEGSM_OS_OPAQUE_SIZE, "sem_t does not fit");
static_assert(alignof(sem_t) <= SIEGSM_OS_OPAQUE_ALIGN, "sem_t alignment");

static pthread_mutex_t *mutex_of(siegsm_mutex_t *m) {
	return (pthread_mutex_t *)(void *)m->opaque;
}

static sem_t *sem_of(siegsm_sem_t *s) {
	return (sem_t *)(void *)s->opaque;
}

static struct timespec deadline(uint32_t timeout_ms) {
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	t.tv_sec += timeout_ms / 1000u;
	t.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
	if (t.tv_nsec >= 1000000000L) {
		t.tv_sec++;
		t.tv_nsec -= 1000000000L;
	}
	return t;
}

void siegsm_mutex_init(siegsm_mutex_t *m) {
	pthread_mutex_init(mutex_of(m), NULL);
}

void siegsm_mutex_lock(siegsm_mutex_t *m) {
	pthread_mutex_lock(mutex_of(m));
}

bool siegsm_mutex_timedlock(siegsm_mutex_t *m, uint32_t timeout_ms) {
	struct timespec t = deadline(timeout_ms);

	return pthread_mutex_timedlock(mutex_of(m), &t) == 0;
}

void siegsm_mutex_unlock(siegsm_mutex_t *m) {
	pthread_mutex_unlock(mutex_of(m));
}

void siegsm_sem_init(siegsm_sem_t *s, unsigned int value) {
	sem_init(sem_of(s), 0, value);
}

void siegsm_sem_destroy(siegsm_sem_t *s) {
	sem_destroy(sem_of(s));
}

void siegsm_sem_post(siegsm_sem_t *s) {
	sem_post(sem_of(s));
}

bool siegsm_sem_timedwait(siegsm_sem_t *s, uint32_t timeout_ms) {
	struct timespec t = deadline(timeout_ms);
	int rc;

	while ((rc = sem_timedwait(sem_of(s), &t)) != 0 && errno == EINTR)
		;
	return rc == 0;
}

uint64_t siegsm_time_us(void) {
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

void siegsm_msleep(uint32_t ms) {
	struct timespec t = {.tv_sec = ms / 1000u, .tv_nsec = (long)(ms % 1000u) * 1000000L};

	while (nanosleep(&t, &t) != 0 && errno == EINTR)
		;
}

static pthread_mutex_t irq_lock = PTHREAD_MUTEX_INITIALIZER;

siegsm_irqstate_t siegsm_irq_save(void) {
	pthread_mutex_lock(&irq_lock);
	return 0;
}

void siegsm_irq_restore(siegsm_irqstate_t state) {
	(void)state;
	pthread_mutex_unlock(&irq_lock);
}
