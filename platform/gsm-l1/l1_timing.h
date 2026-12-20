/* SPDX-License-Identifier: MIT */
/*
 * The stock's downlink timing tracking in the idle camp (doc/hw/gsm-l1.md facts 26-27): each
 * received serving-cell burst's timing word (DSP word 0x8C) with a quality above 0x140 is summed;
 * once a paging period the mean, in TPU ticks, lengthens or shortens one frame by that much.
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
