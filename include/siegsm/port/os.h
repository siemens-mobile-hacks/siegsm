/* SPDX-License-Identifier: MIT */
/*
 * The operating system as layer 1 and the SIM driver use it (doc/api.md, section 4.2): locks,
 * time and a critical section. The host firmware implements every function; a semaphore post
 * must be safe in interrupts.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque storage for the host's lock types; the port checks with static_assert that they fit. */
#define SIEGSM_OS_OPAQUE_SIZE  48
#define SIEGSM_OS_OPAQUE_ALIGN 8

typedef struct {
	_Alignas(SIEGSM_OS_OPAQUE_ALIGN) unsigned char opaque[SIEGSM_OS_OPAQUE_SIZE];
} siegsm_mutex_t;

typedef struct {
	_Alignas(SIEGSM_OS_OPAQUE_ALIGN) unsigned char opaque[SIEGSM_OS_OPAQUE_SIZE];
} siegsm_sem_t;

void siegsm_mutex_init(siegsm_mutex_t *m);
void siegsm_mutex_lock(siegsm_mutex_t *m);
/* true when taken within timeout_ms. */
bool siegsm_mutex_timedlock(siegsm_mutex_t *m, uint32_t timeout_ms);
void siegsm_mutex_unlock(siegsm_mutex_t *m);

void siegsm_sem_init(siegsm_sem_t *s, unsigned int value);
void siegsm_sem_destroy(siegsm_sem_t *s);
/* Interrupt-safe. */
void siegsm_sem_post(siegsm_sem_t *s);
/* true when taken within timeout_ms. */
bool siegsm_sem_timedwait(siegsm_sem_t *s, uint32_t timeout_ms);

/* Monotonic time in microseconds. */
uint64_t siegsm_time_us(void);
/* Blocks the calling thread for at least ms. */
void siegsm_msleep(uint32_t ms);

/* A critical section against the radio's and the SIM's interrupts. */
typedef uint32_t siegsm_irqstate_t;
siegsm_irqstate_t siegsm_irq_save(void);
void siegsm_irq_restore(siegsm_irqstate_t state);

#ifdef __cplusplus
}
#endif
