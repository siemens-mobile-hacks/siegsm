/* SPDX-License-Identifier: MIT */
/*
 * The Osmocom stack's memory (include/siegsm/l23/osmo_mem.h; doc/gsm.md, "When memory runs out").
 *
 * Osmocom treats a failed small allocation as the end: hundreds of places assert on it (which
 * ends the stack's thread, services/telephony) or use the NULL (a data abort, which stops the
 * whole firmware). So the stack's requests go to the shared heap first and, when the heap has no
 * block for one of at most OSMO_MEM_SMALL bytes, to the reserve: a block taken from the heap at
 * the start and kept for this, cut by a first-fit list. Messages, primitives, timers and state
 * machines then go on while something else holds the heap, and come back to the heap as they
 * are freed. A larger request (an RLC/MAC block store, 14 KB; a decoded control block, 124 KB)
 * fails as before: the reserve would have to be as large as it, and the patches make those
 * callers drop the block or fail the procedure, which the network's timers repeat.
 *
 * Short starts at a request the heap fails and ends when the heap has failed nothing for
 * SHORT_HOLD_MS; meanwhile new load is dropped (osmo_mem_short(), osmo_mem_shed()). One line
 * each, once per episode:
 *   telephony: memory short, on the reserve (<bytes> for <bytes> of <bytes>)
 *   telephony: memory short, <bytes> refused (larger than the reserve serves|the reserve is used up)
 *   telephony: memory back (reserve peak <bytes> of <bytes>, <bytes> still used, <n> refused)
 *
 * Only the stack's thread allocates (talloc is not thread-safe); other threads read the stats.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <siegsm/l23/osmo_mem.h>

#define ALIGN 8u
#define SHORT_HOLD_MS 10000u

struct chunk {
	uint32_t size; /* of the chunk, header included */
	uint32_t used;
};

static uint8_t *pool;
static size_t pool_size;
static struct osmo_mem_stats st;
static unsigned long last_fail_ms;
static unsigned long episode_refused;
static bool said_served, said_large, said_full;

static unsigned long clock_ms(void) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long)ts.tv_sec * 1000ul + (unsigned long)ts.tv_nsec / 1000000ul;
}

static osmo_mem_clock_t *now_ms = clock_ms;
static void *(*heap_malloc)(size_t) = malloc;
static void *(*heap_realloc)(void *, size_t) = realloc;
static void (*heap_free)(void *) = free;

void osmo_mem_set_heap(osmo_mem_clock_t *clock, void *(*m)(size_t), void *(*r)(void *, size_t),
	void (*f)(void *)) {
	now_ms = clock ? clock : clock_ms;
	heap_malloc = m ? m : malloc;
	heap_realloc = r ? r : realloc;
	heap_free = f ? f : free;
}

void osmo_mem_test_hooks(osmo_mem_clock_t *clock, void *(*m)(size_t), void *(*r)(void *, size_t),
	void (*f)(void *)) {
	osmo_mem_set_heap(clock, m, r, f);
}

static struct chunk *next(struct chunk *c) {
	return (struct chunk *)((uint8_t *)c + c->size);
}

static bool in_pool(const void *p) {
	return pool && (const uint8_t *)p >= pool && (const uint8_t *)p < pool + pool_size;
}

static void *pool_alloc(size_t n) {
	size_t need = (n + sizeof(struct chunk) + ALIGN - 1) & ~(size_t)(ALIGN - 1);
	uint8_t *end = pool + pool_size;

	for (struct chunk *c = (struct chunk *)pool; (uint8_t *)c < end; c = next(c)) {
		if (c->used)
			continue;
		/* Free neighbours are merged here, not at free(): the list stays one pass. */
		while ((uint8_t *)next(c) < end && !next(c)->used)
			c->size += next(c)->size;
		if (c->size < need)
			continue;
		if (c->size - need >= sizeof(struct chunk) + ALIGN) {
			struct chunk *rest = (struct chunk *)((uint8_t *)c + need);

			rest->size = c->size - (uint32_t)need;
			rest->used = 0;
			c->size = (uint32_t)need;
		}
		c->used = 1;
		st.used += c->size;
		if (st.used > st.peak)
			st.peak = st.used;
		return c + 1;
	}
	return NULL;
}

static void pool_free(void *p) {
	struct chunk *c = (struct chunk *)p - 1;

	c->used = 0;
	st.used -= c->size;
}

static size_t pool_payload(const void *p) {
	return ((const struct chunk *)p - 1)->size - sizeof(struct chunk);
}

int osmo_mem_reserve(size_t bytes) {
	if (pool && st.used)
		return -EBUSY;
	heap_free(pool);
	pool = NULL;
	pool_size = st.reserve = 0;
	bytes &= ~(size_t)(ALIGN - 1);
	if (!bytes)
		return 0;
	if (!(pool = heap_malloc(bytes)))
		return -ENOMEM;
	pool_size = st.reserve = bytes;
	*(struct chunk *)pool = (struct chunk){.size = (uint32_t)bytes, .used = 0};
	return 0;
}

void osmo_mem_stats(struct osmo_mem_stats *out) {
	*out = st;
}

/* The heap served a request: the episode ends once it has failed nothing for a while. What the
 * reserve still holds then (state made during the episode that lives on) is freed when its owner
 * frees it. */
static void heap_served(void) {
	if (!st.short_now || now_ms() - last_fail_ms < SHORT_HOLD_MS)
		return;
	st.short_now = false;
	printf("telephony: memory back (reserve peak %lu of %lu, %lu still used, %lu refused)\n",
	       (unsigned long)st.peak, (unsigned long)st.reserve, (unsigned long)st.used,
	       episode_refused);
	fflush(stdout);
}

static void heap_failed(void) {
	last_fail_ms = now_ms();
	if (st.short_now)
		return;
	st.short_now = true;
	st.episodes++;
	episode_refused = 0;
	said_served = said_large = said_full = false;
}

static void *from_reserve(size_t size) {
	void *p = size <= OSMO_MEM_SMALL && pool ? pool_alloc(size) : NULL;

	if (p) {
		st.served++;
		if (!said_served) {
			said_served = true;
			printf("telephony: memory short, on the reserve (%lu for %lu of %lu)\n",
			       (unsigned long)size, (unsigned long)st.used, (unsigned long)st.reserve);
			fflush(stdout);
		}
		return p;
	}
	st.refused++;
	episode_refused++;
	bool large = size > OSMO_MEM_SMALL || !pool;
	bool *said = large ? &said_large : &said_full;

	if (!*said) {
		*said = true;
		printf("telephony: memory short, %lu refused (%s)\n", (unsigned long)size,
		       large ? "larger than the reserve serves" : "the reserve is used up");
		fflush(stdout);
	}
	return NULL;
}

void *osmo_mem_malloc(size_t size) {
	void *p = heap_malloc(size);

	if (p) {
		heap_served();
		return p;
	}
	if (!size)
		return NULL;
	heap_failed();
	return from_reserve(size);
}

void *osmo_mem_realloc(void *ptr, size_t size) {
	if (!ptr)
		return osmo_mem_malloc(size);
	if (!size) {
		osmo_mem_free(ptr);
		return NULL;
	}
	if (!in_pool(ptr)) {
		void *p = heap_realloc(ptr, size);

		if (p)
			heap_served();
		else
			heap_failed();
		return p; /* the heap's block cannot be measured, so it is not moved to the reserve */
	}
	size_t old = pool_payload(ptr);
	void *p = osmo_mem_malloc(size);

	if (p) {
		memcpy(p, ptr, old < size ? old : size);
		pool_free(ptr);
	}
	return p;
}

void osmo_mem_free(void *ptr) {
	if (in_pool(ptr))
		pool_free(ptr);
	else
		heap_free(ptr);
}

bool osmo_mem_short(void) {
	return st.short_now;
}

bool osmo_mem_shed(void) {
	if (!st.short_now || st.used * 4 < st.reserve * 3)
		return false;
	/* Nothing may come to end the episode while blocks are dropped: ask the heap. */
	void *probe = heap_malloc(OSMO_MEM_SMALL);

	if (!probe)
		return true;
	heap_free(probe);
	return false;
}
