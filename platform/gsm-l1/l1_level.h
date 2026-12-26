/* SPDX-License-Identifier: MIT */
/*
 * The level of a received burst and the gains of the channels in use (doc/hw/gsm-l1-rf.md): word
 * 0x8A is in the monitors' unit and means something only with the gain its own window ran at.
 * Mid-frame interrupt only, and the AGC's phones only.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <siegsm/gsm_l1.h>

#define L1_W_BURST_LEVEL   0x8Au
#define L1_BURST_LEVEL_MAX 0x96Au /* above it no level: bit 15 is the ARM's "taken" */

struct l1_burst {
	struct gsm_l1_channel c;
	uint16_t gain;  /* the state of its window */
	int16_t level;  /* quarter dB */
	uint16_t power; /* -dBm x 8 */
};

/* The receive window published now, which the next frame runs. */
void l1_level_window(struct gsm_l1_channel c, uint16_t gain);
/* The last window's burst, once; false when the DSP has no valid level for it. */
bool l1_level_take(struct l1_burst *b);
/* The raw word of the last burst, also after l1_level_take() marked it (the AFC's and the timing's
 * validity check). */
uint16_t l1_level_word(void);

/* The camp starts or a channel ends: the serving cell's record is empty. */
void l1_camp_gain_start(void);
/* A dedicated or packet channel starts: the gain of its carriers other than the serving cell's
 * comes from the serving cell's. */
void l1_call_gain_start(struct gsm_l1_channel first);
uint16_t l1_call_gain(struct gsm_l1_channel c);
/* The samples its record holds now; 0 when the burst's gain isn't the record's any more. */
unsigned int l1_call_gain_add(const struct l1_burst *b);
/* Moves the gains by the mean of the levels added since. */
void l1_call_gain_move(void);
/* A burst of a dedicated channel: taken and added, and every fourteenth moves the gains. One that may
 * not have been sent (DTX) only counts towards the fourteen; false for it too. */
bool l1_call_burst(struct l1_burst *b, bool sent);
