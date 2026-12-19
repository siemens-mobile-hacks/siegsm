/* SPDX-License-Identifier: MIT */
/*
 * The stock's AFC loop (l1_afc.h; doc/hw/gsm-l1-rf.md facts 37-43). Pure, for the host tests;
 * l1_afc.c feeds it and writes the AFCVAL.
 */
#include <stdbool.h>
#include <stdint.h>

#include "l1_afc.h"

#define AGE_MAX      32000u
#define AGE_INTEGRAL 2u /* the integral runs once the age is above this */
#define DIV_MHZ      26
#define CLASS_SEARCH 0u
#define CLASS_IDLE   2u

struct gain_set {
	uint8_t n;
	uint8_t next[7], dur[7]; /* the schedule: the index after this one, its updates */
	uint8_t g1[7], g2[7];    /* proportional and integral gains, /64 and /(16 * 64) */
};

/* doc/hw/gsm-l1-rf.md fact 41: set 0 for the search, set 1 for the idle camp. */
static const struct gain_set SETS[2] = {
        {4, {1, 2, 3, 3}, {1, 2, 2, 254}, {48, 48, 37, 32}, {0, 0, 0, 0}},
        {7, {1, 2, 3, 4, 5, 6, 6}, {2, 5, 7, 10, 10, 32, 254}, {36, 36, 29, 25, 22, 19, 16},
                {0, 10, 32, 44, 36, 24, 10}},
};

static const uint16_t BAND_MHZ[4] = {900, 1800, 1900, 850}; /* enum gsm_l1_band */

/* The stock's 32-bit arithmetic, without C's overflow. */
static int32_t wrap(int64_t v) {
	return (int32_t)(uint32_t)(uint64_t)v;
}

void l1_afc_track_reset(struct l1_afc_track *t, int32_t f) {
	t->f = f;
	t->integral = 0;
	t->sum = 0;
	t->count = 0;
}

void l1_afc_track_enter(
        struct l1_afc_track *t, uint8_t state, uint8_t band, uint8_t n, bool class_change) {
	uint8_t cls = state == L1_AFC_TRACK_IDLE ? CLASS_IDLE : CLASS_SEARCH;
	uint8_t prev = t->state;
	int cap = 0;

	t->set = state == L1_AFC_TRACK_IDLE ? 1u : 0u;
	t->div = (uint16_t)(BAND_MHZ[band & 3u] / DIV_MHZ * 64);
	t->n = n;
	if (cls == CLASS_SEARCH || cls != t->cls || class_change || prev == 0) {
		t->integral = 0;
		t->age = 0;
		t->left = 0;
	} else {
		int base = (prev == 0x0F || prev == 0x11) && t->age > 800 ? 0x0A : 0x0E;

		cap = base - (n < 9 ? n : 9);
	}
	t->cls = cls;
	t->state = state;

	const struct gain_set *s = &SETS[t->set];

	if (s->n <= cap)
		t->index = (int8_t)(s->n - 1);
	else if (t->index > cap)
		t->index = (int8_t)cap;
	if (t->index < 0)
		t->index = 0;
	if (t->left > s->dur[t->index])
		t->left = s->dur[t->index];
}

void l1_afc_track_sync(struct l1_afc_track *t, int16_t word) {
	t->sum = wrap((int64_t)t->sum + word);
	t->count++;
}

void l1_afc_track_block(struct l1_afc_track *t, int16_t word) {
	int32_t w = word;

	if (w > L1_AFC_TRACK_BLOCK_CLAMP)
		w = L1_AFC_TRACK_BLOCK_CLAMP;
	else if (w < -L1_AFC_TRACK_BLOCK_CLAMP)
		w = -L1_AFC_TRACK_BLOCK_CLAMP;
	t->sum = wrap((int64_t)t->sum + w);
	t->count++;
}

int32_t l1_afc_track_update(struct l1_afc_track *t, int16_t k, int16_t k_prev) {
	const struct gain_set *s = &SETS[t->set];
	int32_t x = t->count ? t->sum / t->count : t->sum;
	int32_t divisor = k_prev;
	bool reload = false;

	t->samples = t->count;
	t->sum = 0;
	t->count = 0;
	if (t->age < AGE_MAX)
		t->age++;
	t->k = k;
	if (divisor == 0 || k == 0) {
		divisor = 1;
		t->rest = 0;
	}
	int idx = t->index;

	if (t->left <= 0 && s->next[idx] != idx) {
		idx = s->next[idx];
		reload = true;
	}
	int32_t sum3 = t->x1 + x + t->x2;

	if (sum3 < 0)
		sum3 = -sum3;
	t->x2 = t->x1;
	t->x1 = (int16_t)x;
	if (t->state == L1_AFC_TRACK_IDLE) {
		if (sum3 > 200 && idx > 2 && t->age < 50) {
			idx = 2;
			reload = true;
		} else if (sum3 > 150 && idx > 3) {
			idx = 3;
			reload = true;
		}
	}
	if (reload)
		t->left = s->dur[idx];
	t->left--;

	int32_t g1 = s->g1[idx], g2 = s->g2[idx], r;

	if (t->age > AGE_INTEGRAL) {
		t->integral = wrap((int64_t)t->integral + wrap((int64_t)x * 64 * t->k) / divisor);
		r = wrap((int64_t)t->rest + (int64_t)t->integral * g2 / 16);
	} else {
		t->rest = 0;
		t->integral = 0;
		r = 0;
	}
	t->rest = r % t->div;
	t->f = wrap((int64_t)t->f + wrap((int64_t)x * 64 * g1 + r) / t->div);
	t->index = (int8_t)idx;
	t->x = (int16_t)x;
	return t->f;
}

bool l1_afc_word_fresh(uint16_t freq, uint16_t level) {
	return (uint16_t)(freq + 0x3FFEu) < 0x7FFDu && (level <= 0x96Au || level == 0xFF80u);
}

uint16_t l1_afc_word_taken(uint16_t freq) {
	return (uint16_t)((freq & 0x3FFFu) + 0x4000u);
}
