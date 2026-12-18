/* SPDX-License-Identifier: MIT */
/*
 * The stock's PPS: which one it sends for the card's TA1, and which rate an echo gives
 * (doc/hw/sim.md fact 24). No hardware access: platform/sim/card.c sends and receives.
 */
#ifndef SIEGSM_PLATFORM_SIM_PPS_H
#define SIEGSM_PLATFORM_SIM_PPS_H

#include <stdbool.h>
#include <stdint.h>

#include <siegsm/port/simhw.h>

struct sim_pps {
	uint8_t len; /* 0: no PPS, the default rate; else 3 (FF 00 FF) or 4 bytes */
	uint8_t req[4];
	bool rate_asked;    /* the stock's state 5: a 4-byte echo may name a rate */
	bool extra_attempt; /* this activation is not counted against the three */
};

/* The PPS for one activation. tries is the stock's PPS counter: 0 at the start, then kept
 * across the start's activations. */
void sim_pps_plan(bool has_ta1, uint8_t ta1, uint8_t *tries, struct sim_pps *out);
/* The echo's length from its first two bytes (PPSS, PPS0): 4 with PPS1, 3 without, 0 when PPSS is
 * not FF. */
unsigned int sim_pps_echo_len(const uint8_t *echo);
/* The rate the echo of sent gives, or -1 when the stock refuses it. */
int sim_pps_rate(const struct sim_pps *sent, const uint8_t *echo, unsigned int len);

#endif
