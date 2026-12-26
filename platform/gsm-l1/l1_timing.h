/* SPDX-License-Identifier: MIT */
/*
 * The stock's downlink timing tracking (doc/hw/gsm-l1.md facts 26-27) from the received bursts'
 * timing words (DSP word 0x8C) with a quality above 0x140. In the idle camp they are summed, and
 * once a paging period their mean, in TPU ticks, lengthens or shortens one frame by that much. On
 * a channel an offset of 4 ticks or more that stays moves one frame by 2.
 * Pure, for the host tests; l1_camp.c feeds it and moves the frame.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define L1_TIMING_QUALITY_MIN 0x140u /* a sample needs a quality above this */

struct l1_timing_track {
	int32_t sum;      /* the stock's T+0x1C */
	int32_t count;    /* T+0x20 */
	int16_t last;     /* the last update's mean (ticks) */
	uint16_t samples; /* and its number of words */
	uint32_t updates;
	uint32_t moves;   /* updates that moved the frame */
	int32_t moved;    /* the ticks they moved it by in all */
};

void l1_timing_reset(struct l1_timing_track *t);
/* Word 0x8F as the stock scales it (x 0x7777 >> 16). */
uint16_t l1_timing_quality(uint16_t word);
/* A burst's timing word with its scaled quality; true when taken. */
bool l1_timing_sample(struct l1_timing_track *t, uint16_t quality, int16_t toa);
/* The update: the mean of the samples since the last one (0 without), the ticks to add to a
 * frame. */
int16_t l1_timing_update(struct l1_timing_track *t);

/* The channels' steps: how fast 312 is reached. */
#define L1_TIMING_STEP_TRAFFIC   1u /* a burst */
#define L1_TIMING_STEP_DEDICATED 9u
#define L1_TIMING_STEP_ACCESS    16u
#define L1_TIMING_STEP_PACKET    1u /* a frame */

struct l1_timing_channel {
	int32_t sum;      /* the stock's T+0x30 */
	uint32_t count;   /* T+0x2C */
	uint32_t counter; /* T+0x28 */
	int32_t mean;     /* T+0x34 */
	uint8_t shift;    /* T+0x38: the next mean is over 1 << shift words */
	uint8_t limit;    /* T+0x3C: the shift at which a small mean starts it all again */
	uint8_t step;     /* T+0x24 */
	int32_t last;     /* the mean at the last check that reached 312, and its number of words */
	uint32_t samples;
};

/* step: L1_TIMING_STEP_*. */
void l1_timing_channel_start(struct l1_timing_channel *c, uint8_t step);
/* A burst's timing word with its scaled quality; true when taken. */
bool l1_timing_channel_sample(struct l1_timing_channel *c, uint16_t quality, int16_t toa);
/* After each burst (packet channel: each frame's bursts): the ticks to add to a frame, -2, 0 or 2. */
int l1_timing_channel_check(struct l1_timing_channel *c);
