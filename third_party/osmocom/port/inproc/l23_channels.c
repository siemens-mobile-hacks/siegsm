/* SPDX-License-Identifier: MIT */
#include <pthread.h>
#include <string.h>

#include <siegsm/l23/osmo_l23_channels.h>

#define HEADER "osmocom BA V1\n"
#define ENTRY  170u

_Static_assert(sizeof(HEADER) - 1 + L23_CHANNELS_NETWORKS * ENTRY == L23_CHANNELS_MAX, "BA file");

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t kept[L23_CHANNELS_MAX];
static size_t kept_n;

bool osmo_l23_channels_valid(const uint8_t *file, size_t bytes) {
	size_t head = sizeof(HEADER) - 1;
	return bytes > head && bytes <= L23_CHANNELS_MAX && (bytes - head) % ENTRY == 0 &&
	       !memcmp(file, HEADER, head);
}

void l23_channels_set(const uint8_t *file, size_t bytes) {
	if (!osmo_l23_channels_valid(file, bytes))
		return;
	pthread_mutex_lock(&lock);
	memcpy(kept, file, kept_n = bytes);
	pthread_mutex_unlock(&lock);
}

size_t osmo_l23_channels(uint8_t *out, size_t size) {
	pthread_mutex_lock(&lock);
	size_t n = kept_n <= size ? kept_n : 0;
	memcpy(out, kept, n);
	pthread_mutex_unlock(&lock);
	return n;
}
