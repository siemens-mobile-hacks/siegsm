/* SPDX-License-Identifier: MIT */
/* The stack's memory (port/osmo_mem.c): the heap first, then the reserve for small requests, the
 * episode's state, and the reserve's own first-fit list under a random load. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <siegsm/l23/osmo_mem.h>

#define RESERVE 8192u
#define HEADER 8u

static bool heap_down;
static unsigned long clock_now;

static unsigned long fake_clock(void) {
	return clock_now;
}

static void *fake_malloc(size_t n) {
	return heap_down ? NULL : malloc(n);
}

static void *fake_realloc(void *p, size_t n) {
	return heap_down ? NULL : realloc(p, n);
}

/* The whole reserve in two requests (one alone is above OSMO_MEM_SMALL): it is one free block. */
static void whole_reserve(void) {
	void *a = osmo_mem_malloc(OSMO_MEM_SMALL);
	void *b = osmo_mem_malloc(RESERVE - OSMO_MEM_SMALL - 2 * HEADER);

	assert(a && b && !osmo_mem_malloc(1));
	osmo_mem_free(a);
	osmo_mem_free(b);
}

static struct osmo_mem_stats stats(void) {
	struct osmo_mem_stats s;

	osmo_mem_stats(&s);
	return s;
}

static void heap_first(void) {
	void *p = osmo_mem_malloc(100);

	assert(p && stats().used == 0 && !osmo_mem_short());
	osmo_mem_free(p);
}

static void reserve_serves_small(void) {
	struct osmo_mem_stats before = stats();
	heap_down = true;
	void *small = osmo_mem_malloc(OSMO_MEM_SMALL);
	void *large = osmo_mem_malloc(OSMO_MEM_SMALL + 1);
	struct osmo_mem_stats s = stats();

	assert(small && !large);
	assert(s.served == before.served + 1 && s.refused == before.refused + 1);
	assert(s.episodes == before.episodes + 1 && s.short_now);
	assert(s.used >= OSMO_MEM_SMALL && s.used <= OSMO_MEM_SMALL + 16);
	memset(small, 0x5a, OSMO_MEM_SMALL);
	/* Short ends once the heap has failed nothing for a while; what the reserve holds stays
	 * there until it is freed. */
	heap_down = false;
	clock_now += 5000;
	osmo_mem_free(osmo_mem_malloc(10));
	assert(osmo_mem_short());
	clock_now += 5000;
	osmo_mem_free(osmo_mem_malloc(10));
	assert(!osmo_mem_short() && stats().used >= OSMO_MEM_SMALL);
	assert(((unsigned char *)small)[OSMO_MEM_SMALL - 1] == 0x5a);
	osmo_mem_free(small);
	assert(stats().used == 0);
}

static void used_up(void) {
	void *p[64];
	unsigned n = 0;

	heap_down = true;
	while (n < 64 && (p[n] = osmo_mem_malloc(1000)))
		n++;
	assert(n >= 7 && n < 9); /* 8 KiB in 1000-byte pieces with their headers */
	assert(!osmo_mem_malloc(1000));
	/* Freed pieces merge again. */
	while (n)
		osmo_mem_free(p[--n]);
	whole_reserve();
	heap_down = false;
	clock_now += 20000;
	osmo_mem_free(osmo_mem_malloc(1));
	assert(!osmo_mem_short());
}

static void realloc_moves(void) {
	heap_down = true;
	char *p = osmo_mem_realloc(NULL, 64);

	assert(p && stats().used);
	strcpy(p, "reserve");
	/* Grows within the reserve while the heap is down, then moves back to the heap. */
	p = osmo_mem_realloc(p, 2000);
	assert(p && !strcmp(p, "reserve"));
	heap_down = false;
	p = osmo_mem_realloc(p, 3000);
	assert(p && !strcmp(p, "reserve") && stats().used == 0);
	osmo_mem_free(p);
	assert(osmo_mem_realloc(osmo_mem_malloc(8), 0) == NULL);
	clock_now += 20000;
	osmo_mem_free(osmo_mem_malloc(1));
	assert(!osmo_mem_short());
}

static void shed(void) {
	void *p[8];
	unsigned n = 0;

	heap_down = true;
	p[n++] = osmo_mem_malloc(1000);
	assert(osmo_mem_short() && !osmo_mem_shed());
	while (stats().used * 4 < RESERVE * 3)
		p[n++] = osmo_mem_malloc(1000);
	assert(osmo_mem_shed());
	/* The heap is asked: room there ends the shedding even with the reserve full. */
	heap_down = false;
	assert(!osmo_mem_shed());
	while (n)
		osmo_mem_free(p[--n]);
	clock_now += 20000;
	osmo_mem_free(osmo_mem_malloc(1));
	assert(!osmo_mem_short());
}

/* Random requests and frees, each block filled with its own byte: no block overlaps another,
 * and the reserve is whole again at the end. */
static void random_load(void) {
	enum { SLOTS = 40 };
	uint8_t *p[SLOTS] = {0};
	size_t len[SLOTS] = {0};

	heap_down = true;
	srand(89);
	for (unsigned round = 0; round < 20000; round++) {
		unsigned i = (unsigned)rand() % SLOTS;

		if (p[i]) {
			for (size_t k = 0; k < len[i]; k++)
				assert(p[i][k] == (uint8_t)i);
			osmo_mem_free(p[i]);
			p[i] = NULL;
		} else {
			len[i] = 1 + (size_t)rand() % 900;
			p[i] = osmo_mem_malloc(len[i]);
			if (p[i])
				memset(p[i], i, len[i]);
		}
	}
	for (unsigned i = 0; i < SLOTS; i++)
		osmo_mem_free(p[i]);
	assert(stats().used == 0);
	whole_reserve();
	heap_down = false;
}

int main(void) {
	osmo_mem_test_hooks(fake_clock, fake_malloc, fake_realloc, NULL);
	/* Without a reserve every request is the heap's. */
	heap_down = true;
	assert(!osmo_mem_malloc(16) && stats().refused == 1);
	heap_down = false;
	clock_now += 20000;
	osmo_mem_free(osmo_mem_malloc(1));
	assert(!osmo_mem_short());

	assert(osmo_mem_reserve(RESERVE) == 0 && stats().reserve == RESERVE);
	heap_first();
	reserve_serves_small();
	used_up();
	realloc_moves();
	shed();
	random_load();
	assert(osmo_mem_reserve(0) == 0 && stats().reserve == 0);
	printf("PASS: osmo_mem: heap first, reserve for small requests, episodes, shedding\n");
	return 0;
}
