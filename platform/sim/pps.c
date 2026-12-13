/* SPDX-License-Identifier: MIT */
/* The stock's PPS rules, doc/hw/sim.md fact 24 (FUN_a05792d8, FUN_a0579040, FUN_a057a278,
 * FUN_a057a2c4, FUN_a057a370). */
#include "pps.h"

#define PPSS        0xFFu
#define PPS0_PPS1   0x10u
#define PPS0_T      0x0Fu
#define TA1_64      0x94u
#define TA1_32      0x95u
#define TA1_32_HIGH 0x96u

/* FF 00 FF: T=0 at the default rate. */
static void default_pps(struct sim_pps *out) {
	out->len = 3;
	out->req[0] = PPSS;
	out->req[1] = 0;
	out->req[2] = PPSS;
}

void sim_pps_plan(bool has_ta1, uint8_t ta1, uint8_t *tries, struct sim_pps *out) {
	uint8_t pps1 = ta1 == TA1_32_HIGH ? TA1_32 : ta1;

	*out = (struct sim_pps){0};
	if (!has_ta1 || ta1 == 0x01u || ta1 == 0x11u)
		return;
	if (pps1 == TA1_64 || pps1 == TA1_32) {
		if (*tries < 2u) {
			out->len = 4;
			out->req[0] = PPSS;
			out->req[1] = PPS0_PPS1;
			out->req[2] = pps1;
			out->req[3] = PPSS ^ PPS0_PPS1 ^ pps1;
			out->rate_asked = true;
			(*tries)++;
		} else if (*tries == 2u) {
			default_pps(out);
			out->rate_asked = true;
			out->extra_attempt = true;
			(*tries)++;
		}
		return;
	}
	default_pps(out);
	if (*tries < UINT8_MAX)
		(*tries)++;
}

unsigned int sim_pps_echo_len(const uint8_t *echo) {
	if (echo[0] != PPSS)
		return 0;
	return (echo[1] & PPS0_PPS1) != 0 ? 4u : 3u;
}

int sim_pps_rate(const struct sim_pps *sent, const uint8_t *echo, unsigned int len) {
	if (len < 3u || echo[0] != PPSS)
		return -1;
	if (len == 3u)
		return echo[2] == (echo[0] ^ echo[1]) && (echo[1] & PPS0_T) == 0 ? HAL_SIM_RATE_372 : -1;
	if (len != 4u || !sent->rate_asked || echo[3] != (echo[0] ^ echo[1] ^ echo[2]))
		return -1;
	switch (echo[2]) {
		case 0x11u:
			return HAL_SIM_RATE_372;
		case TA1_64:
			return HAL_SIM_RATE_64;
		case TA1_32:
			return HAL_SIM_RATE_32;
		default:
			return -1;
	}
}
