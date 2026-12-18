/* SPDX-License-Identifier: MIT */
/* The POSIX reference port (port/host): semaphores and mutexes with timeouts, time, sleep, the
 * critical section, the log and the DNS hand-off. */
#undef NDEBUG
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>

#include <siegsm/port/log.h>
#include <siegsm/port/net.h>
#include <siegsm/port/os.h>

static siegsm_sem_t sem;
static siegsm_mutex_t mutex;

static void *poster(void *arg) {
	(void)arg;
	siegsm_msleep(20);
	siegsm_sem_post(&sem);
	return NULL;
}

static void *locker(void *arg) {
	(void)arg;
	return (void *)(uintptr_t)siegsm_mutex_timedlock(&mutex, 30);
}

int main(void) {
	pthread_t t;
	void *taken;

	uint64_t t0 = siegsm_time_us();
	siegsm_msleep(10);
	assert(siegsm_time_us() - t0 >= 10000u);

	siegsm_sem_init(&sem, 0);
	t0 = siegsm_time_us();
	assert(!siegsm_sem_timedwait(&sem, 15));
	assert(siegsm_time_us() - t0 >= 15000u);
	pthread_create(&t, NULL, poster, NULL);
	assert(siegsm_sem_timedwait(&sem, 2000));
	pthread_join(t, NULL);
	siegsm_sem_post(&sem);
	assert(siegsm_sem_timedwait(&sem, 0));
	siegsm_sem_destroy(&sem);

	siegsm_mutex_init(&mutex);
	siegsm_mutex_lock(&mutex);
	pthread_create(&t, NULL, locker, NULL);
	pthread_join(t, &taken);
	assert(!taken);
	siegsm_mutex_unlock(&mutex);
	assert(siegsm_mutex_timedlock(&mutex, 10));
	siegsm_mutex_unlock(&mutex);

	siegsm_irq_restore(siegsm_irq_save());
	siegsm_log(SIEGSM_LOG_DEBUG, "dropped at the default level\n");
	assert(siegsm_net_dns_server((const uint8_t[4]){10, 0, 2, 3}) == 0);
	return 0;
}
