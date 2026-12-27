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
#define CLASS_CHANNEL 1u /* 0x0E-0x11: an access, a dedicated or the packet channel */
#define CLASS_IDLE   2u
#define CHANNEL_SHIFT 0x33 /* F's move entering (−) and leaving (+) class 1 (fact 40) */
#define HQ_QUALITY   0x140u
/* gsm-l1-rf.md fact 55 */
#define GOOD_QUALITY   0x148u
#define FAST_WORDS     10u
#define FAST_GAIN      32
#define PACKET_QUALITY 0x158u
#define PACKET_GOOD    500u
#define PACKET_OTHER   0x48Fu
#define PACKET_KIND_OTHER 3u
#define PACKET_COMBINED_MIN 4u /* more than */
#define PACKET_GOOD_MIN     2u /* more than */
#define PACKET_OTHER_RATIO  63u /* of 127, taken of all */

struct gain_set {
	uint8_t n;
	uint8_t next[7], dur[7]; /* the schedule: the index after this one, its updates */
	uint8_t g1[7], g2[7];    /* proportional and integral gains, /64 and /(16 * 64) */
};

/* doc/hw/gsm-l1-rf.md fact 41: set 0 the search, set 1 the idle camp, set 2 states 0x0E-0x11. */
static const struct gain_set SETS[3] = {
        {4, {1, 2, 3, 3}, {1, 2, 2, 254}, {48, 48, 37, 32}, {0, 0, 0, 0}},
        {7, {1, 2, 3, 4, 5, 6, 6}, {2, 5, 7, 10, 10, 32, 254}, {36, 36, 29, 25, 22, 19, 16},
                {0, 10, 32, 44, 36, 24, 10}},
        {5, {1, 2, 3, 4, 4}, {2, 3, 16, 20, 254}, {40, 36, 34, 24, 16}, {12, 10, 40, 32, 30}},
};

/* The state's code (fact 40, A0BB36EA): the gain set and the class. */
static uint8_t state_set(uint8_t state) {
	return state <= 0x0Cu ? 0u : state == L1_AFC_TRACK_IDLE ? 1u : 2u;
}

static uint8_t state_class(uint8_t state) {
	if (state <= 0x0Cu)
		return CLASS_SEARCH;
	return state == L1_AFC_TRACK_IDLE ? CLASS_IDLE : CLASS_CHANNEL;
}

static const uint16_t BAND_MHZ[4] = {900, 1800, 1900, 850}; /* enum gsm_l1_band */

/* The stock's 32-bit arithmetic, without C's overflow. */
static int32_t wrap(int64_t v) {
	return (int32_t)(uint32_t)(uint64_t)v;
}

static void clear_words(struct l1_afc_track *t) {
	t->sum = 0;
	t->count = 0;
	t->hq = 0;
	t->good = t->other = (struct l1_afc_category){0};
}

void l1_afc_track_reset(struct l1_afc_track *t, int32_t f) {
	t->f = f;
	t->integral = 0;
	clear_words(t);
}

void l1_afc_track_enter(
        struct l1_afc_track *t, uint8_t state, uint8_t band, uint8_t n, bool class_change) {
	uint8_t cls = state_class(state);
	uint8_t prev = t->state;
	int cap = 0;

	if (prev != 0 && cls != t->cls) {
		if (cls == CLASS_CHANNEL)
			t->f = wrap((int64_t)t->f - CHANNEL_SHIFT);
		else if (t->cls == CLASS_CHANNEL)
			t->f = wrap((int64_t)t->f + CHANNEL_SHIFT);
	}
	t->set = state_set(state);
	t->div = (uint16_t)(BAND_MHZ[band & 3u] / DIV_MHZ * 64);
	t->n = n;
	if (cls == CLASS_SEARCH || cls != t->cls || class_change || prev == 0) {
		t->integral = 0;
		t->age = 0;
		t->left = 0;
		t->q = 0;
		t->q_step = 0;
	} else if (state == L1_AFC_TRACK_IDLE) {
		int base = (prev == L1_AFC_TRACK_TRAFFIC || prev == L1_AFC_TRACK_PACKET) && t->age > 800 ? 0x0A : 0x0E;

		cap = base - (n < 9 ? n : 9);
	} else {
		cap = state >= 0x0Fu && state <= 0x11u ? 3 : 1;
	}
	t->fast = state == L1_AFC_TRACK_TRAFFIC && prev != state;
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

static int32_t clamped(int16_t word) {
	if (word > L1_AFC_TRACK_BLOCK_CLAMP)
		return L1_AFC_TRACK_BLOCK_CLAMP;
	return word < -L1_AFC_TRACK_BLOCK_CLAMP ? -L1_AFC_TRACK_BLOCK_CLAMP : word;
}

static void add(struct l1_afc_track *t, int16_t word) {
	t->sum = wrap((int64_t)t->sum + clamped(word));
	t->count++;
}

void l1_afc_track_burst(struct l1_afc_track *t, int16_t word, uint16_t quality) {
	if (quality >= HQ_QUALITY)
		t->hq++;
	add(t, word);
}

void l1_afc_track_burst_if_good(struct l1_afc_track *t, int16_t word, uint16_t quality) {
	if (quality >= HQ_QUALITY)
		t->hq++;
	if (quality >= GOOD_QUALITY)
		add(t, word);
}

static void add_category(struct l1_afc_category *c, int16_t word, bool take) {
	if (!take) {
		c->refused++;
		return;
	}
	c->sum = wrap((int64_t)c->sum + clamped(word));
	c->count++;
}

void l1_afc_track_packet(struct l1_afc_track *t, int16_t word, uint16_t quality, uint16_t kind) {
	if (kind == PACKET_KIND_OTHER) {
		add_category(&t->other, word, quality > PACKET_OTHER);
	} else if (quality >= PACKET_GOOD) {
		add_category(&t->good, word, quality > PACKET_GOOD);
	} else if (quality > PACKET_QUALITY) {
		t->hq++;
		add(t, word);
	}
}

static int32_t mean(int32_t sum, unsigned int count) {
	return count ? sum / (int32_t)count : 0;
}

int32_t l1_afc_track_mean(const struct l1_afc_track *t) {
	return mean(wrap((int64_t)t->sum + t->good.sum), t->count + t->good.count);
}

bool l1_afc_track_fast(struct l1_afc_track *t) {
	if (!t->fast || t->count != FAST_WORDS)
		return false;
	t->f = wrap((int64_t)t->f + mean(t->sum, t->count) * 64 * FAST_GAIN / t->div);
	clear_words(t);
	return true;
}

/* Callback 2 (A0BB3E52), state 0x11: the category that gives the measurement; false without one. */
static bool packet_word(const struct l1_afc_track *t, int32_t *x) {
	if (t->count + t->good.count > PACKET_COMBINED_MIN)
		*x = l1_afc_track_mean(t);
	else if (t->good.count > PACKET_GOOD_MIN)
		*x = mean(t->good.sum, t->good.count);
	else if (t->other.count * 127u >= PACKET_OTHER_RATIO * (t->other.count + t->other.refused))
		*x = mean(t->other.sum, t->other.count);
	else
		return false;
	return true;
}

/* The drift predictor's table (A0CB13DC, fact 51): {age, divisor, coefficient} and the factor by
 * the uplink's lowest power control level. */
static const struct {
	uint16_t age, div;
	int16_t coef;
} PREDICT[4] = {{4, 1, 5}, {60, 3, 270}, {600, 50, 32}, {900, 100, 16}};
#define PREDICT_FACTOR_NONE 5u
static const uint8_t PREDICT_FACTOR[32] = {0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x5A, 0x46, 0x46,
        0x45, 0x42, 0x40, 0x3F, 0x3E, 0x3D, 0x3C, 0x34, 0x32, 0x30, 0x2C, 0x2C, 0x2C, 0x2C, 0x2C,
        0x2C, 0x2C, 0x2C, 0x2C, 0x2C, 0x2C, 0x2C, 0x2C};

static void predict(struct l1_afc_track *t, bool measured) {
	const unsigned int n = sizeof(PREDICT) / sizeof(PREDICT[0]);

	(void)measured; /* past the table (unreachable: the step stops at the last) it would count */
	if (t->q_step < n && t->age == PREDICT[t->q_step].age) {
		t->q_step++;
		if (t->q_step == n)
			t->q_step = n - 1;
	}
	unsigned int factor = t->pcl < 32 ? PREDICT_FACTOR[t->pcl] : PREDICT_FACTOR_NONE;
	int32_t target = wrap((int64_t)t->k * (int64_t)factor * PREDICT[t->q_step].coef * t->slope);

	if (t->cls == CLASS_CHANNEL)
		target = wrap(-(int64_t)target);
	target /= 128;
	t->q = wrap((int64_t)t->q + wrap((int64_t)target - t->q) / PREDICT[t->q_step].div);
}

int32_t l1_afc_track_update(struct l1_afc_track *t, int16_t k, int16_t k_prev) {
	const struct gain_set *s = &SETS[t->set];
	int32_t x = l1_afc_track_mean(t);
	int32_t divisor = k_prev;
	bool reload = false, measured = true;
	uint16_t hq = t->hq;
	int idx = t->index;

	if (t->state == L1_AFC_TRACK_PACKET && !packet_word(t, &x)) {
		measured = false;
		x = 0;
		if (idx > 3) {
			idx = 3;
			reload = true;
		}
	}
	t->samples = (uint16_t)(t->count + t->good.count);
	clear_words(t);
	if (t->fast) {
		t->fast = false;
		t->integral = 0;
	}
	if (t->age < AGE_MAX)
		t->age++;
	t->k = k;
	if (divisor == 0 || k == 0) {
		divisor = 1;
		t->rest = 0;
	}

	/* Callback 1 (A0BB3EFE), states 0x0F and 0x10: no word of high quality, no measurement. */
	if ((t->state == L1_AFC_TRACK_TRAFFIC || t->state == L1_AFC_TRACK_DEDICATED) && hq == 0) {
		measured = false;
		x = 0;
		if (idx > 2) {
			idx = 2;
			reload = true;
		}
	}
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
	} else if (t->state == L1_AFC_TRACK_TRAFFIC || t->state == L1_AFC_TRACK_PACKET) {
		int32_t step = x - t->x2; /* x₋₁, already shifted */

		if (step < 0)
			step = -step;
		if ((sum3 > 180 || step > 78) && idx > 2) {
			idx = 2;
			reload = true;
		}
	}
	if (t->state == L1_AFC_TRACK_IDLE || t->state == L1_AFC_TRACK_TRAFFIC || t->state == L1_AFC_TRACK_PACKET)
		predict(t, measured);
	if (reload)
		t->left = s->dur[idx];
	t->left--;

	int32_t g1 = s->g1[idx], g2 = s->g2[idx], r;

	if (!measured) {
		t->integral = wrap((int64_t)t->q * t->k) / 128 / divisor;
		r = wrap((int64_t)t->rest + t->integral);
	} else if (t->age > AGE_INTEGRAL) {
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

void l1_afc_start_init(struct l1_afc_start *s, int32_t model) {
	*s = (struct l1_afc_start){.f = model};
}

int32_t l1_afc_start_search(struct l1_afc_start *s, int32_t model) {
	uint8_t next = (uint8_t)(s->calls + 1u);

	if (next > 40u) {
		s->calls = (uint8_t)(s->calls - 4u);
		s->f -= (s->f - model) / 16;
		s->moves++;
	} else {
		s->calls = next;
	}
	return s->f;
}

void l1_afc_start_learn(struct l1_afc_start *s, uint8_t state, uint16_t count, uint16_t hq,
        int32_t f) {
	if (state == L1_AFC_TRACK_IDLE || state == L1_AFC_TRACK_ACCESS) {
		if (count != 1 || hq != 1) {
			s->sum = 0;
			s->n = 0;
			return;
		}
		s->sum = wrap((int64_t)s->sum + f);
		if (++s->n < 30u)
			return;
		s->f += (s->sum / s->n - s->f) / 4;
		s->sum = 0;
		s->n = 0;
		s->calls = 0;
		s->moves++;
	} else if (state >= 0x0Fu && state <= 0x11u && hq >= 3) {
		s->f += (f - s->f) / 16;
		s->moves++;
	}
}

bool l1_afc_word_fresh(uint16_t freq, uint16_t level) {
	return (uint16_t)(freq + 0x3FFEu) < 0x7FFDu && (level <= 0x96Au || level == 0xFF80u);
}

uint16_t l1_afc_word_taken(uint16_t freq) {
	return (uint16_t)((freq & 0x3FFFu) + 0x4000u);
}
