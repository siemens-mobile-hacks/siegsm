/* SPDX-License-Identifier: MIT */
/* The burst level word 0x8A: which samples count, with which gain, and the gains they move. */
#include <assert.h>
#include <errno.h>

#include <siegsm/port/l1hw.h>

#include "fake_agc.h"
#include "l1_level.h"

struct l1_sched_state l1;
static uint16_t word;

uint16_t l1hw_dsp_shared_get(unsigned int w) { assert(w == 0x8Au); return word; }
void l1hw_dsp_shared_set(unsigned int w, uint16_t v) { assert(w == 0x8Au); word = v; }

static const struct gsm_l1_channel serving = {GSM_L1_BAND_GSM900, 30}, other = {GSM_L1_BAND_GSM900, 60};

/* A window with its burst, received at power_x8; false when the level isn't taken. */
static bool burst(struct gsm_l1_channel c, unsigned power_x8, struct l1_burst *b) {
	uint16_t gain = l1_call_gain(c);

	l1_level_window(c, gain);
	l1.frames++;
	word = (uint16_t)(fake_level(power_x8, gain) * 4);
	return l1_call_burst(b, true);
}

static void check_word(void) {
	struct l1_burst b;

	l1_level_window(serving, 40);
	word = 800;
	assert(!l1_level_take(&b) && word == 800); /* published, not run yet */
	l1.frames++;
	assert(l1_level_take(&b));
	assert(b.level == 200 && b.gain == 40 && b.power == 900 - 320 - 400 && b.c.arfcn == 30);
	assert(word == (800 | 0x8000)); /* the DSP's next level is told from this one */
	assert(l1_level_word() == 800);
	l1.frames++;
	assert(!l1_level_take(&b)); /* no window */
	l1_level_window(serving, 40);
	l1.frames++;
	assert(!l1_level_take(&b) && word == (800 | 0x8000)); /* no new level */

	static const uint16_t bad[] = {0xFFD5, 0x96B, 0xFFFF, 0x8000};
	for (unsigned i = 0; i < 4; i++) {
		l1_level_window(serving, 40);
		l1.frames++;
		word = bad[i];
		assert(!l1_level_take(&b) && word == bad[i]);
	}
	l1_level_window(serving, 40);
	l1.frames++;
	word = 0x96A;
	assert(l1_level_take(&b));

	fake_agc_on = false; /* the S68 */
	l1_level_window(serving, 40);
	l1.frames++;
	word = 800;
	assert(!l1_level_take(&b) && word == 800);
	fake_agc_on = true;
}

static void check_gains(void) {
	struct l1_burst b;

	l1.cell = serving;
	fake_gain[30] = 40;
	fake_gain[60] = 11;
	l1_call_gain_start(other);
	assert(l1_call_gain(serving) == 40 && l1_call_gain(other) == 40); /* not the channel's own */

	/* Levels 40 too high on the other carrier: ten steps, at the fourteenth burst. */
	for (unsigned i = 1; i <= 13; i++) {
		assert(burst(other, 900 - 8 * 40 - 2 * 240, &b) && b.level == 240 && b.gain == 40);
		assert(l1_call_gain(other) == 40);
	}
	assert(burst(other, 900 - 8 * 40 - 2 * 240, &b) && b.gain == 40);
	assert(l1_call_gain(other) == 50 && l1_call_gain(serving) == 40 && fake_gain[60] == 11);

	/* The next at the new gain: the same power, the level at the reference. */
	for (unsigned i = 1; i <= 14; i++)
		assert(burst(other, 900 - 8 * 40 - 2 * 240, &b) && b.level == 200 && b.power == 100);
	assert(l1_call_gain(other) == 50);

	/* The serving carrier's is the channel's own state. */
	for (unsigned i = 1; i <= 14; i++)
		assert(burst(serving, 900 - 8 * 40 - 2 * 160, &b));
	assert(fake_gain[30] == 30 && l1_call_gain(serving) == 30 && l1_call_gain(other) == 50);

	/* No valid level: the gains stay. */
	l1_call_gain_start(other);
	for (unsigned i = 0; i < 30; i++) {
		l1_level_window(other, l1_call_gain(other));
		l1.frames++;
		word = 0xFFD5;
		assert(!l1_call_burst(&b, true));
	}
	assert(l1_call_gain(other) == 30);

	/* A burst that wasn't sent stays out of the mean and counts to the fourteen; the fourteenth
	 * is in the mean (EL71 A0BEC37C). */
	l1_call_gain_start(other);
	for (unsigned i = 1; i <= 13; i++) {
		l1_level_window(other, 30);
		l1.frames++;
		word = (uint16_t)(fake_level(880, 30) * 4);
		assert(!l1_call_burst(&b, false) && l1_call_gain(other) == 30);
	}
	assert(burst(other, 900 - 8 * 30 - 2 * 240, &b) && l1_call_gain(other) == 40);
	l1_call_gain_start(other);

	/* A burst received before a move says nothing about the new state. */
	b = (struct l1_burst){.c = other, .gain = 29, .level = 400};
	l1_call_gain_add(&b);
	l1_call_gain_move();
	assert(l1_call_gain(other) == 30);
}

int main(void) {
	fake_agc_on = true;
	check_word();
	check_gains();
	return 0;
}
