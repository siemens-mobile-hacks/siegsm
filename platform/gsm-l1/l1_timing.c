/* SPDX-License-Identifier: MIT */
/* The idle camp's downlink timing tracking (l1_timing.h). */
#include <stdbool.h>
#include <stdint.h>

#include "l1_timing.h"

void l1_timing_reset(struct l1_timing_track *t) {
	*t = (struct l1_timing_track){0};
}

uint16_t l1_timing_quality(uint16_t word) {
	return (uint16_t)(((uint32_t)word * 0x7777u) >> 16);
}

bool l1_timing_sample(struct l1_timing_track *t, uint16_t quality, int16_t toa) {
	if (quality <= L1_TIMING_QUALITY_MIN)
		return false;
	t->sum = (int32_t)((uint32_t)t->sum + (uint32_t)(int32_t)toa);
	t->count++;
	return true;
}

int16_t l1_timing_update(struct l1_timing_track *t) {
	/* The stock divides the sum and the count as 16-bit values, truncating toward zero. */
	int16_t sum = (int16_t)t->sum, count = (int16_t)t->count;
	int16_t mean = count ? (int16_t)(sum / count) : 0;

	t->samples = (uint16_t)t->count;
	t->sum = 0;
	t->count = 0;
	t->last = mean;
	t->updates++;
	if (mean) {
		t->moves++;
		t->moved += mean;
	}
	return mean;
}
