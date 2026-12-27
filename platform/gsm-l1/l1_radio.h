/* SPDX-License-Identifier: MIT */
/*
 * The transceiver's part of the TPU windows: how far ahead of a strobe its telegrams go, what they are,
 * the uplink burst's events. One l1_radio.c a chip family (sgold2, sgold); l1_windows.c composes the
 * windows. Interrupt context, but for l1_radio_calibrated().
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "l1_internal.h"

struct l1_txpwr_cal;

/* What a receiver window is for: the windows' times and, on the S68, the gain depend on it. */
enum l1_radio_use {
	L1_USE_RX,      /* a burst of the channel */
	L1_USE_SYNC,    /* the FCCH and SCH search, a monitor at a given state */
	L1_USE_SERVING, /* the serving cell's monitor */
	L1_USE_MONITOR, /* a neighbour's, the scan's, an interference measurement */
};

/* Ticks from the telegram or event to the strobe; second 0: no such telegram. */
struct l1_radio_lead {
	uint16_t channel, second, gain, rxon;
};
const struct l1_radio_lead *l1_radio_lead(enum l1_radio_use use);

/* The slots a window's telegrams are in. */
struct l1_radio_slots {
	uint8_t channel, second, gain;
};

/* Writes the telegrams that tune to a channel, and the one of a gain state. */
void l1_radio_tune(unsigned int bank, struct l1_radio_slots s, struct gsm_l1_channel c, unsigned int mode);
void l1_radio_gain(unsigned int bank, unsigned int slot, enum l1_radio_use use, uint8_t band,
        uint16_t state);
/* The uplink burst's telegrams, and its events from the channel's to the end; tick 0 is the frame
 * after the timing advance (l1_win_tx()). */
void l1_radio_tx_slots(unsigned int bank, struct gsm_l1_channel c);
void l1_radio_tx_events(struct l1_win *w, bool high_band, bool normal);
/* The operation of the events that send the init telegrams. */
uint16_t l1_radio_init_op(void);
/* The transmit calibration was read, or NULL: it is unusable. Thread. */
void l1_radio_calibrated(const struct l1_txpwr_cal *cal);

/* Adds an event at its place in tick order among those from index from on: the TPU runs a window's
 * events in list order. */
void l1_win_sorted(struct l1_win *w, unsigned int from, uint16_t op, unsigned int group, uint16_t tick,
        uint32_t tr);
