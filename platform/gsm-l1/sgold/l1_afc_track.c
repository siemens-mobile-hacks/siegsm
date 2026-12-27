/* SPDX-License-Identifier: MIT */
/* The crystal's model and loop (l1_afc.h; the addresses are S65v58's). */
#include <string.h>

#include "l1_afc.h"

#define SLOPE_MIN 0x14BF
#define SLOPE_MAX 0x7FA1

static uint16_t u16(const uint8_t *p) {
	return (uint16_t)(p[0] | p[1] << 8);
}

enum l1_afc_status l1_afc_parse(const uint8_t *data, uint32_t size, uint8_t version, struct l1_afc_cal *cal) {
	if (version != 0 || size != L1_AFC_MODEL_SIZE)
		return L1_AFC_BAD_MODEL;
	cal->low = u16(data) >> 1;
	cal->high = u16(data + 2) >> 1;
	cal->offset = (int8_t)data[6];
	cal->brk = data[7] << 8;
	cal->a = (int32_t)(u16(data + 0x1A) | (uint32_t)u16(data + 0x1C) << 16);
	cal->s = (int16_t)u16(data + 0x1E);
	return cal->low >= SLOPE_MIN && cal->low <= SLOPE_MAX && cal->high >= SLOPE_MIN && cal->high <= SLOPE_MAX
	               ? L1_AFC_OK
	               : L1_AFC_BAD_MODEL;
}

int32_t l1_afc_model(const struct l1_afc_cal *cal, int dk) {
	int t = (dk - 2467) / 4 + cal->offset - 139;

	t = t < -181 ? -181 : t > 181 ? 181 : t;
	return (int32_t)((uint32_t)(cal->s * t + 2 * cal->a - (int16_t)(t * t) * t * 32 / 85) << 8);
}

uint16_t l1_afc_value(const struct l1_afc_cal *cal, int32_t f) { /* A135B446 */
	int64_t v = f;

	if (v <= (int64_t)cal->low * cal->brk) {
		v = v < 0 ? 0 : v / cal->low;
	} else {
		int64_t most = (int64_t)(cal->high - (cal->high >> 10)) << 16;

		v -= (int64_t)(cal->low - cal->high) * cal->brk;
		v = (v > most ? most : v) / cal->high;
	}
	return (uint16_t)(v >> 1);
}

/* The schedule (A13CA31A idle, A13CA328 the others): each step's next one and its updates. */
struct step {
	uint8_t next, updates;
};
static const struct step IDLE[] = {{6, 2}, {2, 0x11}, {3, 0x12}, {4, 0x14}, {5, 0x16}, {6, 0x18}, {6, 0xFF}};
static const struct step CHANNEL[] = {{4, 2}, {2, 2}, {3, 0x24}, {4, 0x2C}, {4, 0xFF}};

/* The gains by band (A13CA382, A13CA332): GSM 900 and 850, DCS 1800, PCS 1900. */
struct gain {
	int16_t direct, integral;
};
static const struct gain IDLE_GAIN[3][7] = {
	{{0x4E24, 0}, {0x3F7D, 0x0EF5}, {0x3A9B, 0x0CBF}, {0x35B9, 0x0AB5}, {0x30D7, 0x08DA}, {0x2BF4, 0x072B},
	 {0x2712, 0x05AA}},
	{{0x282E, 0}, {0x20A5, 0x07B1}, {0x1E23, 0x068E}, {0x1BA0, 0x0582}, {0x191D, 0x048D}, {0x169A, 0x03B0},
	 {0x1417, 0x02EA}},
	{{0x25C4, 0}, {0x1EAF, 0x073B}, {0x1C53, 0x0629}, {0x19F7, 0x052D}, {0x179B, 0x0447}, {0x153E, 0x0377},
	 {0x12E2, 0x02BD}},
};
static const struct gain CHANNEL_GAIN[3][5] = {
	{{0x4E24, 0}, {0x4E24, 0x016B}, {0x2D10, 0x0330}, {0x2A6E, 0x0237}, {0x2712, 0x016B}},
	{{0x282E, 0}, {0x282E, 0x00BA}, {0x172C, 0x01A4}, {0x15D2, 0x0123}, {0x1417, 0x00BA}},
	{{0x25C4, 0}, {0x25C4, 0x00AF}, {0x15C8, 0x018A}, {0x1482, 0x0112}, {0x12E2, 0x00AF}},
};

#define HOLDOFF_ACCESS    0x2F9D
#define HOLDOFF_DEDICATED 0x0B34
#define HOLDOFF_LONG      0x2617
#define GOOD_WORD         0x13Fu
#define WORD_MAX          2000
#define JUMP_THREE        180
#define JUMP_ONE          78

void l1_afc_track_init(struct l1_afc_track *t) {
	*t = (struct l1_afc_track){.holdoff = HOLDOFF_ACCESS, .n = 2};
}

static void clear(struct l1_afc_track *t) {
	t->sum = 0;
	t->count = t->hq = 0;
}

void l1_afc_track_search(struct l1_afc_track *t, uint8_t band, int32_t model) { /* A13432CC */
	if (t->credit < 3u)
		t->f = model;
	t->credit -= t->credit > 0;
	t->state = L1_AFC_TRACK_SEARCH;
	t->band = band;
	clear(t);
}

void l1_afc_track_sync(struct l1_afc_track *t, int16_t word) { /* A13432AC */
	static const int16_t K[4] = {30212, 15536, 14604, 32455};

	t->f += (word * K[t->band & 3u]) >> 1;
	t->x = word;
	t->samples = 1;
}

void l1_afc_track_enter(struct l1_afc_track *t, uint8_t state, uint8_t band, uint8_t n) {
	int16_t least = state == L1_AFC_TRACK_ACCESS || state == L1_AFC_TRACK_TRAFFIC ? HOLDOFF_ACCESS
	                                                                              : HOLDOFF_DEDICATED;

	if (state != L1_AFC_TRACK_PACKET && t->holdoff < least)
		t->holdoff = least;
	if (state == L1_AFC_TRACK_IDLE) { /* A13433F4 */
		int first = (t->holdoff < HOLDOFF_LONG ? 14 : 10) - (n < 9u ? n : 9);

		t->first = (uint8_t)(first > 6 ? 6 : first);
	} else {
		t->first = state == L1_AFC_TRACK_ACCESS || state == L1_AFC_TRACK_DEDICATED ? 4u : 1u;
	}
	t->state = state;
	t->band = band;
	t->n = n;
	t->fresh = true;
	t->bad = false;
	clear(t);
}

void l1_afc_track_burst(struct l1_afc_track *t, int16_t word, uint16_t quality, uint16_t least) {
	if (quality > GOOD_WORD)
		t->hq++;
	if (quality <= least && least)
		return;
	t->sum += word < -WORD_MAX ? -WORD_MAX : word > WORD_MAX ? WORD_MAX : word;
	t->count++;
}

static int32_t size(int32_t v) {
	return v < 0 ? -v : v;
}

static void average(struct l1_afc_track *t) { /* A1342AAA, every fourth update */
	if (++t->mean_skip < 4u)
		return;
	t->mean_skip = 0;
	int16_t v = (int16_t)((t->integral + 8) >> 4);

	t->restart += (int16_t)(v - t->mean[t->mean_at]);
	t->mean[t->mean_at] = v;
	t->mean_at = (uint8_t)((t->mean_at + 1u) % L1_AFC_MEAN);
}

void l1_afc_track_update(struct l1_afc_track *t, int16_t k, int16_t k_prev) { /* A1342B46 */
	bool idle = t->state == L1_AFC_TRACK_IDLE, watched = t->state == L1_AFC_TRACK_TRAFFIC || t->state == L1_AFC_TRACK_PACKET;
	const struct step *schedule = idle ? IDLE : CHANNEL;
	unsigned int band = t->band == 1u || t->band == 2u ? t->band : 0u, index = t->index;
	int16_t x = (int16_t)(t->count ? t->sum / t->count : 0), before = idle ? k_prev : t->k;
	bool load = false;

	t->samples = t->count;
	/* A stretch of traffic without good words: the stock goes on with its predictor, FW89 stays. */
	t->bad = t->state == L1_AFC_TRACK_TRAFFIC && !t->fresh && (int)t->bad >= (int)t->hq;
	if (idle && t->holdoff >= 86 && t->holdoff >= before / 16)
		t->holdoff = (int16_t)(t->holdoff - before / 16);
	clear(t);
	t->k = k;
	if (t->bad)
		x = 0;
	if (t->left <= 0) {
		load = true;
		index = index ? schedule[index].next : t->first;
	}
	if (watched) {
		int32_t three = size((int16_t)(x + t->x1 + t->x2)), one = size((int16_t)(x - t->x1));

		t->x2 = t->x1;
		t->x1 = x;
		if (three > JUMP_THREE && index > 2u) {
			load = true;
			index = 2;
		}
		if (one > JUMP_ONE && t->first <= index) {
			load = true;
			index = t->first;
		}
	}
	if (t->fresh) {
		t->fresh = false;
		t->x1 = t->x2 = 0;
		t->integral = t->restart;
		index = 0;
		load = true;
	}
	if (load) {
		t->index = (uint8_t)index;
		t->left = schedule[index].updates;
	}
	t->left--;

	const struct gain *g = idle ? &IDLE_GAIN[band][index] : &CHANNEL_GAIN[band][index];

	t->x = x;
	if (!t->bad) {
		if (before)
			t->integral += x * g->integral / before;
		t->f += (x * g->direct + k * t->integral) >> 1;
	}
	average(t);
	t->credit += t->credit < 3u;
}

bool l1_afc_word_fresh(uint16_t freq, uint16_t level) {
	return (uint16_t)(freq + 0x3FFEu) < 0x7FFDu && (level <= 0x96Au || level == 0xFF80u);
}

uint16_t l1_afc_word_taken(uint16_t freq) {
	return (uint16_t)((freq & 0x3FFFu) + 0x4000u);
}
