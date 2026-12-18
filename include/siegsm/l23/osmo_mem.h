/* SPDX-License-Identifier: MIT */
/*
 * The Osmocom stack's memory: the shared heap first, then a reserve of its own for small requests
 * (osmo_mem.c). talloc.c calls osmo_mem_malloc(), osmo_mem_realloc() and osmo_mem_free() in place
 * of the C library's (port/talloc/replace.h), so nearly every allocation of the stack comes here.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/* The largest request the reserve serves: the LLC's frames (a 4 KiB message with its headers)
 * are the largest of the stack's small requests. */
#define OSMO_MEM_SMALL 5120u

struct osmo_mem_stats {
	size_t reserve;          /* bytes held for the stack */
	size_t used;             /* bytes of it in use, headers included */
	size_t peak;             /* the most in use at once */
	unsigned long served;    /* requests the reserve served */
	unsigned long refused;   /* requests nothing could serve */
	unsigned long episodes;  /* times the heap ran short */
	bool short_now;          /* the heap is short now */
};

/* Takes the reserve from the heap: 0, or -ENOMEM. Without it every request goes to the heap. */
int osmo_mem_reserve(size_t bytes);
void osmo_mem_stats(struct osmo_mem_stats *out);

/* The heap failed a request and has not served the stack for a while since: new load (the TUN's
 * uplink packets) is dropped. */
bool osmo_mem_short(void);
/* Short, and the reserve more than three quarters used: layer 1's data blocks are dropped too. */
bool osmo_mem_shed(void);

void *osmo_mem_malloc(size_t size);
void *osmo_mem_realloc(void *ptr, size_t size);
void osmo_mem_free(void *ptr);

/* The time osmo_mem uses (the monotonic clock, in ms) and the heap it tries first; NULL keeps
 * the C library's. For a host whose heap is not malloc(), and for tests. Call before the stack
 * allocates. */
typedef unsigned long osmo_mem_clock_t(void);
void osmo_mem_set_heap(osmo_mem_clock_t *clock, void *(*heap_malloc)(size_t),
	void *(*heap_realloc)(void *, size_t), void (*heap_free)(void *));
/* API 0 name of osmo_mem_set_heap(). */
void osmo_mem_test_hooks(osmo_mem_clock_t *clock, void *(*heap_malloc)(size_t),
	void *(*heap_realloc)(void *, size_t), void (*heap_free)(void *));
