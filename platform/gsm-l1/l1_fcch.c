/* SPDX-License-Identifier: MIT */
/* The rules of the FCCH and SCH search (l1_fcch.h). */
#include "l1_fcch.h"

#define THRESHOLD_FIRST 0x73u
#define THRESHOLD_MIN   0x6F
#define THRESHOLD_MAX   0x7D
#define THRESHOLD_MISS  11 /* lower after a try without an FCCH */
#define THRESHOLD_BELOW 7  /* under the quality of the one found */
#define TRIES           4
#define TRIES_AFC       5  /* more once the AFC has moved */
#define KEPT_FADES      4
#define FREQ_MAX        0x167

#define FRAME_BITS   1250u /* of 8 ticks */
#define HALF_FRAME   625
#define FCCH_SPACING (10u * FRAME_BITS)
#define MULTIFRAME   (51u * FRAME_BITS)
#define SPACING_OFF  30

static uint16_t threshold(int t) {
	return (uint16_t)(t < THRESHOLD_MIN ? THRESHOLD_MIN : t > THRESHOLD_MAX ? THRESHOLD_MAX : t);
}

void l1_fcch_start(struct l1_fcch_search *s) {
	*s = (struct l1_fcch_search){.threshold = THRESHOLD_FIRST, .tries = TRIES};
}

void l1_fcch_missed(struct l1_fcch_search *s) {
	s->now.valid = false;
	s->threshold = threshold(s->threshold - THRESHOLD_MISS);
	s->tries--;
}

void l1_fcch_found(struct l1_fcch_search *s, uint16_t quality, int16_t freq, uint32_t time) {
	s->now = (struct l1_fcch_burst){.valid = true, .quality = quality, .freq = freq, .time = time};
	s->threshold = threshold(quality - THRESHOLD_BELOW);
}

/* The FCCHs of a multiframe are 10 frames apart, the last and the next one's first 11. */
static bool spaced(const struct l1_fcch_burst *a, const struct l1_fcch_burst *b) {
	if (!a->valid || !b->valid)
		return false;
	uint32_t apart = (b->time - a->time) / 8u + HALF_FRAME;
	int off = (int)(apart % MULTIFRAME % FCCH_SPACING) - HALF_FRAME;

	return (off >= -SPACING_OFF && off <= SPACING_OFF) ||
	       (off >= (int)FRAME_BITS - SPACING_OFF && off <= (int)FRAME_BITS + SPACING_OFF);
}

enum l1_fcch_next l1_fcch_sch(struct l1_fcch_search *s, bool decoded) {
	if (decoded && s->now.freq <= FREQ_MAX && s->now.freq >= -FREQ_MAX)
		return L1_FCCH_CAMP;
	s->tries++;
	if (decoded || spaced(&s->kept, &s->now)) {
		s->tries += TRIES_AFC;
		s->kept = s->now;
		return L1_FCCH_AFC;
	}
	if (!s->kept.valid || s->now.quality >= s->kept.quality)
		s->kept = s->now;
	else
		s->kept.quality = s->kept.quality > THRESHOLD_MIN + KEPT_FADES ? s->kept.quality - KEPT_FADES
		                                                              : THRESHOLD_MIN;
	return L1_FCCH_AGAIN;
}

bool l1_fcch_over(const struct l1_fcch_search *s, uint32_t elapsed) {
	return s->tries <= 0 || elapsed > L1_FCCH_TICKS;
}
