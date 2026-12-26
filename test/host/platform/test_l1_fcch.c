/* SPDX-License-Identifier: MIT */
/* The rules of the FCCH and SCH search (l1_fcch.c), and whole searches on a model of a cell. */
#include <assert.h>
#include <stdio.h>

#include "l1_fcch.h"

#define FRAME 10000u

static void check_threshold(void) {
	struct l1_fcch_search s;

	l1_fcch_start(&s);
	assert(s.threshold == 0x73 && s.tries == 4);
	l1_fcch_missed(&s);
	assert(s.threshold == 0x6F && s.tries == 3);
	l1_fcch_found(&s, 0x79, 0, 0);
	assert(s.threshold == 0x72);
	l1_fcch_found(&s, 0x92, 0, 0);
	assert(s.threshold == 0x7D); /* the stock S75's second FC_INIT */
	l1_fcch_missed(&s);
	assert(s.threshold == 0x72);
	l1_fcch_found(&s, 0x60, 0, 0);
	assert(s.threshold == 0x6F);
	l1_fcch_start(&s);
	for (int i = 0; i < 4; i++) {
		assert(!l1_fcch_over(&s, 0));
		l1_fcch_missed(&s);
	}
	assert(l1_fcch_over(&s, 0));
	l1_fcch_start(&s);
	assert(!l1_fcch_over(&s, 118 * FRAME) && l1_fcch_over(&s, 119 * FRAME));
}

/* The answer to an SCH that didn't decode, for a second FCCH this much later. */
static enum l1_fcch_next second(uint32_t ticks) {
	struct l1_fcch_search s;

	l1_fcch_start(&s);
	l1_fcch_found(&s, 0x90, -980, 5000);
	assert(l1_fcch_sch(&s, false) == L1_FCCH_AGAIN && s.tries == 5);
	l1_fcch_found(&s, 0x90, -990, 5000 + ticks);
	return l1_fcch_sch(&s, false);
}

static void check_frequency(void) {
	struct l1_fcch_search s;

	l1_fcch_start(&s);
	l1_fcch_found(&s, 0x90, 0x167, 0);
	assert(l1_fcch_sch(&s, true) == L1_FCCH_CAMP);
	l1_fcch_found(&s, 0x90, -0x167, 0);
	assert(l1_fcch_sch(&s, true) == L1_FCCH_CAMP);
	/* A decoded SCH vouches for the frequency. */
	l1_fcch_start(&s);
	l1_fcch_found(&s, 0x90, 0x168, 0);
	assert(l1_fcch_sch(&s, true) == L1_FCCH_AFC && s.tries == 10);
	/* So does a second burst where one belongs, and nowhere else. */
	assert(second(10 * FRAME) == L1_FCCH_AFC);
	assert(second(11 * FRAME) == L1_FCCH_AFC);
	assert(second(51 * FRAME) == L1_FCCH_AFC);
	assert(second(41 * FRAME) == L1_FCCH_AFC);
	assert(second(10 * FRAME + 240) == L1_FCCH_AFC);
	assert(second(10 * FRAME - 240) == L1_FCCH_AFC);
	assert(second(10 * FRAME + 260) == L1_FCCH_AGAIN);
	assert(second(10 * FRAME - 260) == L1_FCCH_AGAIN);
	assert(second(12 * FRAME) == L1_FCCH_AGAIN);
	assert(second(5 * FRAME) == L1_FCCH_AGAIN);
	assert(second(15 * FRAME + 3000) == L1_FCCH_AGAIN);
	/* The better burst is kept, and fades: a false strong one doesn't stay for ever. */
	l1_fcch_start(&s);
	l1_fcch_found(&s, 0x75, 0, 0);
	(void)l1_fcch_sch(&s, false);
	for (int i = 0; i < 2; i++) {
		l1_fcch_found(&s, 0x70, 0, 3 * FRAME);
		assert(l1_fcch_sch(&s, false) == L1_FCCH_AGAIN && s.kept.time == 0);
	}
	assert(s.kept.quality == 0x6F);
	l1_fcch_found(&s, 0x70, 0, 3 * FRAME);
	(void)l1_fcch_sch(&s, false);
	assert(s.kept.time == 3 * FRAME);
}

static uint32_t seed;

static unsigned rnd(unsigned n) {
	seed = seed * 1103515245u + 12345u;
	return (seed >> 16) % n;
}

/*
 * A cell whose FCCHs come out at a quality of about q and an offset of f; in a try's window a burst of
 * noise passes one time in `noise`, at up to 0x74. The SCH decodes when it is the right burst's and the
 * offset is under 500 Hz. True when it camps; *afc the wrong frequencies the AFC got.
 */
static bool search(int q, int f, unsigned noise, unsigned *afc) {
	struct l1_fcch_search s;
	uint32_t now = 6, phase = rnd(51);

	l1_fcch_start(&s);
	while (!l1_fcch_over(&s, now * FRAME)) {
		bool found = false, real = false;

		for (unsigned k = 0; k < L1_FCCH_WINDOWS && !found; k++, now++) {
			unsigned t3 = (now + phase) % 51u;
			int quality = q + (int)rnd(9) - 4;

			if (noise && rnd(noise * L1_FCCH_WINDOWS) == 0 && 0x74 >= s.threshold) {
				found = true;
				l1_fcch_found(&s, 0x74, (int16_t)(rnd(8000) - 4000), now * FRAME + rnd(FRAME));
			} else if (t3 < 50 && t3 % 10u == 0 && quality >= s.threshold) {
				found = real = true;
				l1_fcch_found(&s, (uint16_t)quality, (int16_t)f, now * FRAME + 1000);
			}
		}
		if (!found) {
			l1_fcch_missed(&s);
			continue;
		}
		now += 3;
		switch (l1_fcch_sch(&s, real && f < 500 && f > -500)) {
			case L1_FCCH_CAMP:
				return true;
			case L1_FCCH_AFC:
				if (!real)
					++*afc;
				f -= f * 7 / 10;
				now += L1_FCCH_WAIT_FRAMES;
				break;
			case L1_FCCH_AGAIN:
				break;
		}
	}
	return false;
}

static unsigned camps(int q, int f, unsigned noise, unsigned *afc) {
	unsigned n = 0;

	*afc = 0;
	seed = 1;
	for (unsigned i = 0; i < 1000; i++)
		n += search(q, f, noise, afc);
	return n;
}

static void check_searches(void) {
	unsigned wrong;

	/* A good cell, on frequency and as far off as an E71's (-990 Hz) or an EL71's (410). */
	assert(camps(0x90, 20, 0, &wrong) == 1000 && !wrong);
	assert(camps(0x90, -990, 0, &wrong) == 1000 && !wrong);
	assert(camps(0x90, 410, 0, &wrong) == 1000 && !wrong);
	/* A weak one that a threshold of 0x73 takes one time in nine. */
	unsigned weak = camps(0x6F, 100, 0, &wrong);
	assert(weak > 900); /* 1 - 8/9 (4/9)^3; a fixed 0x73 would find 38 % */
	/* False bursts in every third try cost time, not the frequency. */
	unsigned noisy = camps(0x90, 100, 3, &wrong);
	printf("test_l1_fcch: weak %u, noisy %u, %u false\n", weak, noisy, wrong);
	assert(noisy > 990 && wrong < 10);
	/* No cell: over after four tries. */
	assert(camps(0, 0, 0, &wrong) == 0);
}

int main(void) {
	check_threshold();
	check_frequency();
	check_searches();
	return 0;
}
