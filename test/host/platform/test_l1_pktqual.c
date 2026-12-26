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

static uint8_t frames(struct l1_interf *f, uint16_t level) {
	const uint16_t all[4] = {level, level, level, level};

	assert(!l1_interf_frame(f, all));
	assert(l1_interf_frame(f, all));
	return l1_interf_level(f, f->tn, 50);
}

/* I_LEVEL (TS 45.008 10.3) with C at -60 dBm, as EL71 A0B1BE1C and A0E11D34 compute it. */
static void check_interference(void) {
	static const uint8_t coded[][2] = {{40, 0}, {59, 0}, {60, 1}, {61, 1}, {62, 2}, {87, 14}, {88, 15}, {125, 15}};
	static const uint8_t window[16] = {1, 1, 2, 2, 4, 5, 8, 11, 16, 22, 32, 45, 64, 90, 128, 181};
	struct l1_interf f;

	for (unsigned int i = 0; i < sizeof(coded) / sizeof(coded[0]); i++) {
		l1_interf_reset(&f, 1, 0);
		assert(l1_interf_level(&f, 1, 50) == L1_NO_I_LEVEL);
		assert(frames(&f, coded[i][0] * 8u) == coded[i][1]);
	}
	/* Nothing before the first average is complete; then each sample counts 2^(-n/2). */
	for (unsigned int n = 0; n < 16; n++) {
		l1_interf_reset(&f, 0, n);
		for (unsigned int i = 1; i < window[n]; i++)
			assert(frames(&f, 640) == L1_NO_I_LEVEL);
		assert(frames(&f, 640) == 11);
	}
	l1_interf_reset(&f, 0, 4);
	for (unsigned int i = 0; i < 4; i++)
		frames(&f, 640);
	assert(frames(&f, 480) == 8 && f.slot[0].value == 600u << 8);
	for (unsigned int i = 0; i < 40; i++)
		frames(&f, 480);
	assert(l1_interf_level(&f, 0, 50) == 1);

	/* Four timeslots, none past 7; the stronger frame of the two; what wasn't measured stays out. */
	l1_interf_reset(&f, 6, 0);
	assert(!l1_interf_frame(&f, (uint16_t[]){640, 480, 480, 480}));
	assert(l1_interf_frame(&f, (uint16_t[]){560, L1_INTERF_NONE, 480, 480}));
	assert(l1_interf_level(&f, 6, 50) == 6 && l1_interf_level(&f, 7, 50) == 1);
	assert(l1_interf_level(&f, 5, 50) == L1_NO_I_LEVEL);
	l1_interf_reset(&f, 6, 0);
	frames(&f, L1_INTERF_NONE);
	assert(l1_interf_level(&f, 6, 50) == L1_NO_I_LEVEL);

	assert(l1_interf_age(0) == 26 && l1_interf_age(4) == 104 && l1_interf_age(15) == 4706);
}

int main(void) {
	check_interference();
	check_sign_var();
	check_hopping();
	check_long_transfer();
	return 0;
}
