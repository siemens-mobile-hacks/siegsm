/* SPDX-License-Identifier: MIT */
/* SIGN_VAR (TS 45.008 10.2.3.1.2) as EL71 A0B1B134 and A0B1B61E compute it. */
#include <assert.h>
#include <string.h>

#include "l1_pktqual.h"

static struct l1_pktqual q;

static void block(uint16_t a, uint16_t b, uint16_t c, uint16_t d, unsigned int bcch) {
	const uint16_t level[4] = {a, b, c, d};

	l1_pktqual_block(&q, level, bcch);
}

static void check_sign_var(void) {
	l1_pktqual_reset(&q);
	assert(q.sign_var == 63);
	block(640, 640, 640, 640, 15);
	assert(q.sign_var == 0);

	/* 2 dB either way: a variance of 16/3 dB^2 in steps of 0.25; then its mean with the still block. */
	l1_pktqual_restart(&q);
	assert(q.sign_var == 0); /* the last value until the next block */
	block(624, 656, 624, 656, 15);
	assert(q.sign_var == 21);
	block(640, 640, 640, 640, 15);
	assert(q.sign_var == 10);

	/* 10 dB either way is past the scale. */
	l1_pktqual_restart(&q);
	block(560, 720, 560, 720, 15);
	assert(q.sign_var == 63);
}

/* The bursts of a hopping channel count among their own kind, three of a kind at least. */
static void check_hopping(void) {
	l1_pktqual_reset(&q);
	block(480, 640, 640, 640, 1);
	assert(q.sign_var == 0);
	block(640, 640, 480, 640, 11);
	assert(q.sign_var == 0);
	l1_pktqual_restart(&q);
	block(624, 0, 640, 656, 13); /* 4 dB^2 of three bursts */
	assert(q.sign_var == 16);
	block(0, 400, 800, 100, 3);
	assert(q.sign_var == 16 && q.blocks == 1);
}

static void check_long_transfer(void) {
	l1_pktqual_reset(&q);
	for (unsigned int i = 0; i < 100000; i++)
		block(0, 1023, 0, 1023, 15);
	assert(q.sign_var == 63);
	l1_pktqual_reset(&q);
	for (unsigned int i = 0; i < 1000; i++)
		block(624, 656, 624, 656, 15);
	assert(q.sign_var == 21);
}

int main(void) {
	check_sign_var();
	check_hopping();
	check_long_transfer();
	return 0;
}
