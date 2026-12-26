/* SPDX-License-Identifier: MIT */
/*
 * What a packet transfer reports of its channel (TS 45.008 10.2.3, doc/hw/gsm-l1.md "The packet channel's
 * quality report"). Pure, for the host tests; l1_pdch.c holds the state.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define L1_PKTQUAL_NO_VAR 63u /* SIGN_VAR's largest value, also what an unmeasured one is sent as */

struct l1_pktqual {
	uint32_t sum;    /* the blocks' variances in (1/8 dB)^2, six times */
	uint16_t blocks;
	uint8_t sign_var;
};

void l1_pktqual_reset(struct l1_pktqual *q);
/* A block's bursts in -dBm x 8; bcch names those received on the BCCH carrier, one bit each. */
void l1_pktqual_block(struct l1_pktqual *q, const uint16_t level[4], unsigned int bcch);
/* The value was reported: the next block starts a new mean. */
void l1_pktqual_restart(struct l1_pktqual *q);

/*
 * The interference on the packet channel's timeslots (TS 45.008 10.3), from the carrier's level in the
 * two frames of a 26-multiframe without a block of the channel's.
 */
#define L1_INTERF_SLOTS 4u
#define L1_INTERF_NONE  UINT16_MAX /* a level not measured */
#define L1_INTERF_FIRST 0xFFu      /* count: the first average is complete */
#define L1_NO_I_LEVEL   0xFFu

struct l1_interf {
	uint8_t tn, n; /* the slots measured: n from tn on */
	uint8_t n_avg;
	bool half;     /* the first of the two frames is there */
	uint16_t level[L1_INTERF_SLOTS]; /* its levels, -dBm x 8 */
	struct {
		uint32_t value; /* -dBm x 8, 8 fraction bits; the plain sum before the first average */
		uint8_t count;
	} slot[L1_INTERF_SLOTS];
};

/* Nothing measured; up to four timeslots from tn, none past 7. n_avg is N_AVG_I (0 to 15). */
void l1_interf_reset(struct l1_interf *f, unsigned int tn, unsigned int n_avg);
/* A frame's levels. True when it completes a pair, whose stronger levels are then in level[] and
 * counted. */
bool l1_interf_frame(struct l1_interf *f, const uint16_t level[L1_INTERF_SLOTS]);
/* I_LEVEL of timeslot tn against C (as RXLEV), or L1_NO_I_LEVEL. */
uint8_t l1_interf_level(const struct l1_interf *f, unsigned int tn, uint8_t c);
/* The frames a measurement stays good for after the channel ended. */
uint32_t l1_interf_age(unsigned int n_avg);
