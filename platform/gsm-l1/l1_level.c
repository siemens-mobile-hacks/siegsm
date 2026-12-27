/* SPDX-License-Identifier: MIT */
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_internal.h"
#include "l1_level.h"

#define TAKEN       0x8000u
#define MOVE_BURSTS 13u /* EL71 A0BEC336 */

enum { SERVING, OTHER, RECORDS };

static struct {
	bool unread;
	uint32_t frame;
	struct gsm_l1_channel c;
	uint16_t gain;
} window;
static uint16_t word;

/* EL71 A8F1E5C0 and A8F1E5E4. The serving carrier's state is the channel's own (l1_agc.c). */
static struct {
	uint16_t gain; /* OTHER's */
	struct gsm_l1_channel c;
	int32_t sum;
	uint16_t n;
} record[RECORDS];
static uint8_t bursts;

void l1_level_window(struct gsm_l1_channel c, uint16_t gain) {
	window.c = c;
	window.gain = gain;
	window.frame = l1.frames + 1u;
	window.unread = true;
}

uint16_t l1_level_word(void) {
	uint16_t raw = l1hw_dsp_shared_get(L1_W_BURST_LEVEL);

	if (raw != (word | TAKEN))
		word = raw;
	return word;
}

/* EL71 A0A75924, A0A75982. */
bool l1_level_take(struct l1_burst *b) {
	uint16_t raw = l1hw_dsp_shared_get(L1_W_BURST_LEVEL);

	(void)l1_level_word();
	if (!l1_agc_on() || !window.unread || (int32_t)(l1.frames - window.frame) < 0)
		return false;
	window.unread = false;
	if (raw > L1_BURST_LEVEL_MAX)
		return false;
	l1hw_dsp_shared_set(L1_W_BURST_LEVEL, raw | TAKEN);
	b->c = window.c;
	b->gain = window.gain;
	b->level = (int16_t)(raw >> 2);
	b->power = l1_agc_power(b->c, b->gain, b->level);
	return true;
}

static unsigned int record_of(struct gsm_l1_channel c) {
	return c.band == l1.cell.band && c.arfcn == l1.cell.arfcn ? SERVING : OTHER;
}

void l1_camp_gain_start(void) {
	l1_agc_pace_start();
	memset(record, 0, sizeof(record));
	bursts = 0;
}

/* EL71 A0B22248: one step from the serving cell's state at the reference level, so that only the
 * calibrations of the two carriers make a difference. */
void l1_call_gain_start(struct gsm_l1_channel first) {
	l1_camp_gain_start();
	record[OTHER].c = first;
	record[OTHER].gain = l1_agc_start(first, l1_agc_gain(l1.cell));
}

uint16_t l1_call_gain(struct gsm_l1_channel c) {
	return record_of(c) == SERVING ? l1_agc_gain(c) : record[OTHER].gain;
}

unsigned int l1_call_gain_add(const struct l1_burst *b) {
	unsigned int i = record_of(b->c);

	if (b->gain != l1_call_gain(b->c))
		return 0; /* a window from before the last move */
	record[i].c = b->c;
	record[i].sum += b->level;
	return ++record[i].n;
}

void l1_call_gain_move(void) {
	for (unsigned int i = 0; i < RECORDS; i++) {
		if (!record[i].n)
			continue;
		int16_t mean = (int16_t)(record[i].sum / record[i].n);

		if (i == SERVING)
			(void)l1_agc_mean(record[i].c, l1_agc_gain(record[i].c), mean);
		else
			record[i].gain = l1_agc_moved(record[i].c, record[i].gain, mean);
		record[i].sum = 0;
		record[i].n = 0;
	}
}

/* EL71 A0BEC37C. */
bool l1_call_burst(struct l1_burst *b, bool sent) {
	bool valid = l1_level_take(b) && sent;

	if (valid)
		l1_call_gain_add(b);
	if (++bursts > MOVE_BURSTS) {
		bursts = 0;
		l1_call_gain_move();
	}
	return valid;
}
