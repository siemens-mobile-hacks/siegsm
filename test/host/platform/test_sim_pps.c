/* SPDX-License-Identifier: MIT */
/* platform/sim's PPS rules against doc/hw/sim.md fact 24: the PPS the stock sends for each TA1
 * over a start's activations, and the rate each echo gives. */
#include <stdio.h>
#include <string.h>

#include "pps.h"

static int failures;

static void expect(int ok, const char *what) {
	if (!ok) {
		fprintf(stderr, "FAIL %s\n", what);
		failures++;
	}
}

static int is(const struct sim_pps *p, unsigned int len, const uint8_t *req) {
	return p->len == len && (len == 0 || memcmp(p->req, req, len) == 0);
}

static const uint8_t DEFAULT_PPS[] = {0xFF, 0x00, 0xFF};

int main(void) {
	struct sim_pps p;
	uint8_t tries;

	/* No PPS, the default rate: no TA1, TA1 01 or 11. */
	tries = 0;
	sim_pps_plan(false, 0, &tries, &p);
	expect(p.len == 0 && tries == 0, "no TA1: no PPS");
	sim_pps_plan(true, 0x11, &tries, &p);
	expect(p.len == 0 && tries == 0, "TA1 11: no PPS");
	sim_pps_plan(true, 0x01, &tries, &p);
	expect(p.len == 0 && tries == 0, "TA1 01: no PPS");

	/* 94, 95, and 96 asked as 95: two PPS with PPS1, then FF 00 FF with one more activation,
	 * then none. */
	static const struct {
		uint8_t ta1;
		uint8_t req[4];
	} rated[] = {
	        {0x94, {0xFF, 0x10, 0x94, 0x7B}},
	        {0x95, {0xFF, 0x10, 0x95, 0x7A}},
	        {0x96, {0xFF, 0x10, 0x95, 0x7A}},
	};
	for (unsigned int i = 0; i < sizeof(rated) / sizeof(rated[0]); i++) {
		tries = 0;
		for (unsigned int n = 0; n < 2; n++) {
			sim_pps_plan(true, rated[i].ta1, &tries, &p);
			expect(is(&p, 4, rated[i].req) && p.rate_asked && !p.extra_attempt,
			        "TA1 94/95/96: PPS with PPS1 on the first two activations");
		}
		sim_pps_plan(true, rated[i].ta1, &tries, &p);
		expect(is(&p, 3, DEFAULT_PPS) && p.rate_asked && p.extra_attempt,
		        "TA1 94/95/96: FF 00 FF third, not counted");
		sim_pps_plan(true, rated[i].ta1, &tries, &p);
		expect(p.len == 0, "TA1 94/95/96: no PPS after that");
		sim_pps_plan(true, rated[i].ta1, &tries, &p);
		expect(p.len == 0 && tries == 3, "TA1 94/95/96: still none");
	}

	/* Any other TA1 (the owner's EL71 card's 18 among them): FF 00 FF on every activation. */
	for (unsigned int ta1 = 0; ta1 < 256; ta1++) {
		if (ta1 == 0x01 || ta1 == 0x11 || (ta1 >= 0x94 && ta1 <= 0x96))
			continue;
		tries = 0;
		for (unsigned int n = 0; n < 300; n++) {
			sim_pps_plan(true, (uint8_t)ta1, &tries, &p);
			if (!is(&p, 3, DEFAULT_PPS) || p.rate_asked || p.extra_attempt) {
				fprintf(stderr, "FAIL TA1 %02x activation %u: not FF 00 FF\n", ta1, n);
				failures++;
				break;
			}
		}
	}

	/* The echo's length from PPS0, and PPSS. */
	expect(sim_pps_echo_len((const uint8_t[]){0xFF, 0x10}) == 4, "echo with PPS1: 4 bytes");
	expect(sim_pps_echo_len((const uint8_t[]){0xFF, 0x00}) == 3, "echo without PPS1: 3 bytes");
	expect(sim_pps_echo_len((const uint8_t[]){0xFE, 0x10}) == 0, "echo without FF: refused");

	/* Echoes. */
	struct sim_pps asked = {.len = 4, .rate_asked = true};
	struct sim_pps plain = {.len = 3, .rate_asked = false};

	expect(sim_pps_rate(&asked, (const uint8_t[]){0xFF, 0x10, 0x95, 0x7A}, 4) == HAL_SIM_RATE_32,
	        "95 echoed: rate 2");
	expect(sim_pps_rate(&asked, (const uint8_t[]){0xFF, 0x10, 0x94, 0x7B}, 4) == HAL_SIM_RATE_64,
	        "94 echoed: rate 1");
	expect(sim_pps_rate(&asked, (const uint8_t[]){0xFF, 0x10, 0x11, 0xFE}, 4) == HAL_SIM_RATE_372,
	        "11 echoed: rate 0");
	expect(sim_pps_rate(&asked, (const uint8_t[]){0xFF, 0x10, 0x18, 0xF7}, 4) == -1,
	        "18 echoed: refused");
	expect(sim_pps_rate(&asked, (const uint8_t[]){0xFF, 0x10, 0x95, 0x7B}, 4) == -1,
	        "bad PCK: refused");
	expect(sim_pps_rate(&asked, (const uint8_t[]){0xFF, 0x00, 0xFF}, 3) == HAL_SIM_RATE_372,
	        "PPS1 left out of the echo: rate 0");
	expect(sim_pps_rate(&plain, (const uint8_t[]){0xFF, 0x00, 0xFF}, 3) == HAL_SIM_RATE_372,
	        "FF 00 FF echoed: rate 0");
	expect(sim_pps_rate(&plain, (const uint8_t[]){0xFF, 0x10, 0x95, 0x7A}, 4) == -1,
	        "a rate echoed to FF 00 FF: refused");
	expect(sim_pps_rate(&plain, (const uint8_t[]){0xFF, 0x01, 0xFE}, 3) == -1,
	        "T=1 echoed: refused");
	expect(sim_pps_rate(&plain, (const uint8_t[]){0xFF, 0x00, 0xFE}, 3) == -1,
	        "bad PCK without PPS1: refused");

	if (failures == 0)
		printf("test_sim_pps: OK\n");
	return failures == 0 ? 0 : 1;
}
