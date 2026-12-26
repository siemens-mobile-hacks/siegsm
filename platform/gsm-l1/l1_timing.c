/* SPDX-License-Identifier: MIT */
/* The downlink timing tracking of the idle camp and of the channels (l1_timing.h). */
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

#define CHANNEL_CHECK   312u   /* the counter from which the mean is looked at */
#define CHANNEL_SUM_MAX 26000  /* above it the mean is looked at right away */
#define CHANNEL_OFFSET  4      /* the smallest mean that moves a frame (ticks) */
#define CHANNEL_MOVE    2
#define CHANNEL_SHIFTS  8u

static void channel_clear(struct l1_timing_channel *c) {
	c->sum = 0;
	c->count = 0;
	c->counter = 0;
	c->mean = 0;
	c->shift = 0;
	c->limit = 2;
}

void l1_timing_channel_start(struct l1_timing_channel *c, uint8_t step) {
	*c = (struct l1_timing_channel){.step = step};
	channel_clear(c);
}

bool l1_timing_channel_sample(struct l1_timing_channel *c, uint16_t quality, int16_t toa) {
	if (quality <= L1_TIMING_QUALITY_MIN)
		return false;
	c->sum += toa;
	c->count++;
	if (c->sum > CHANNEL_SUM_MAX)
		c->counter = CHANNEL_CHECK + 1u;
	if (c->count != 1u << c->shift)
		return true;
	c->mean = c->sum >> c->shift;
	if (c->shift < CHANNEL_SHIFTS)
		c->shift++;
	if (c->shift != c->limit)
		return true;
	if (c->mean > -CHANNEL_OFFSET && c->mean < CHANNEL_OFFSET)
		channel_clear(c);
	else if (c->limit < CHANNEL_SHIFTS)
		c->limit++;
	return true;
}

int l1_timing_channel_check(struct l1_timing_channel *c) {
	int move = 0;

	c->counter += c->step;
	if (c->counter < CHANNEL_CHECK)
		return 0;
	if (c->mean >= CHANNEL_OFFSET)
		move = CHANNEL_MOVE;
	else if (c->mean <= -CHANNEL_OFFSET)
		move = -CHANNEL_MOVE;
	c->last = c->mean;
	c->samples = c->count;
	channel_clear(c);
	return move;
}
