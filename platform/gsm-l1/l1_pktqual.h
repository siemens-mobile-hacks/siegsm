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
