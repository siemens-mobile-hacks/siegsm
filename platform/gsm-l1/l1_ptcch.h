/* SPDX-License-Identifier: MIT */
/*
 * The continuous timing advance of a packet channel (TS 45.010 6.5.2, TS 45.002 table 6), as the stock runs it
 * (FW89's doc/hw/gsm-l1-dsp.md "Continuous timing advance on EL71"). The frames 12 and 38 of every
 * 52-multiframe are 16 slots over 416 frames: an access burst goes out in the slot of the index the network
 * gave, and each four slots carry a block with the advances of all indices. Pure, for the host tests;
 * l1_pdch.c holds the state.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define L1_PTCCH_SLOTS 16u /* an index past them: none */

struct l1_ptcch {
	uint8_t index, tn;
	bool wide;      /* access bursts of 11 bits */
	bool sent;      /* a burst went out: the network has something to answer */
	bool receiving; /* until a good block */
};

struct l1_ptcch_frame {
	bool tx, rx;
	bool first; /* the first burst of a block */
};

/* A changed index or timeslot starts over. */
void l1_ptcch_set(struct l1_ptcch *p, uint8_t index, uint8_t tn, bool wide);
/* What the frame fn of the channel on tn carries, called once for every frame. */
struct l1_ptcch_frame l1_ptcch_frame(struct l1_ptcch *p, uint32_t fn, uint8_t tn);
/* The block being received had its last burst just before fn: up to three frames, for a DSP that is late. */
bool l1_ptcch_block_due(const struct l1_ptcch *p, uint32_t fn);
/* The octet of the own index of a good block: true for an advance, which ends the reception. */
bool l1_ptcch_answer(struct l1_ptcch *p, uint8_t octet);
