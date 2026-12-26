/* SPDX-License-Identifier: MIT */
/*
 * The receive gains of layer 1 (l1_agc.h): every channel has a gain state, the stock's start-up
 * one at first, moved by each of its measurements as the stock moves it, and the windows that
 * receive or measure it take that state. The calibration comes from the phone's own EELITE.
 * The S68 keeps its fixed gains: its HD155165BP takes the front-end bits as stage switches
 * (board-s68.md facts 73, 76), so the stock's ranges don't map onto it.
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_agc.h"
#include "l1_internal.h"

static struct l1_agc_cal cal;
static uint16_t gain[L1HW_RF_CHANNELS];
static int load_result = 1; /* 1: not loaded yet */

#define AGC_ON l1hw_agc_enabled()

static uint8_t agc_copy[L1_AGC_BLOCKS][L1HW_CAL_INLINE_MAX]; /* small blocks the index holds itself */

void l1_find_blocks(const uint16_t *ids, unsigned int n, struct l1_agc_src *src,
                    uint8_t (*copy)[L1HW_CAL_INLINE_MAX]) {
	memset(src, 0, sizeof(*src) * n);
	for (unsigned int b = 0; b < n; b++) {
		struct l1hw_cal_block e;

		if (l1hw_cal_eelite(ids[b], &e) != 0)
			continue;
		const uint8_t *data = e.data;

		if (data == e.inline_data) {
			memcpy(copy[b], e.inline_data, L1HW_CAL_INLINE_MAX);
			data = copy[b];
		}
		src[b] = (struct l1_agc_src){data, e.size, e.version, true};
	}
}

uint16_t gsm_l1_band_mask(void) {
	const uint16_t id = 299;
	struct l1_agc_src src;
	uint8_t copy[1][L1HW_CAL_INLINE_MAX];

	l1_find_blocks(&id, 1, &src, copy);
	return l1_band_mask(&src);
}

void l1_agc_load(void) {
	struct l1_agc_src src[L1_AGC_BLOCKS];

	for (unsigned int i = 0; i < L1HW_RF_CHANNELS; i++)
		gain[i] = L1HW_RF_GAIN_INITIAL;
	if (!AGC_ON || load_result != 1)
		return;
	l1_find_blocks(l1_agc_block_id, L1_AGC_BLOCKS, src, agc_copy);
	load_result = l1_agc_parse(src, &cal);
}

int l1_agc_status(unsigned int *bad_block_id) {
	if (bad_block_id)
		*bad_block_id = load_result < 0 ? l1_agc_block_id[cal.bad_block] : 0;
	return load_result;
}

static unsigned int index_of(struct gsm_l1_channel c) {
	return l1hw_rf_index(c.band, c.arfcn);
}

uint16_t l1_agc_gain(struct gsm_l1_channel c) {
	unsigned int i = index_of(c);

	return AGC_ON && i < L1HW_RF_CHANNELS ? gain[i] : L1HW_RF_GAIN_INITIAL;
}

uint8_t l1_agc_measured(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	unsigned int i = index_of(c);

	if (!AGC_ON || i >= L1HW_RF_CHANNELS || load_result == 1)
		return l1_rxlev_of(level);
	if (gain[i] == used) /* else the window ran before the last move (A0B220FE) */
		gain[i] = l1_agc_next(&cal, c.band, i, used, level);
	return l1_agc_rxlev(l1_agc_power_x8(&cal, c.band, i, used, level));
}

uint16_t l1_agc_scanned(struct gsm_l1_channel c, uint16_t used, int16_t level, bool early) {
	if (level < 0)
		return L1_SCAN_NONE;
	if (!AGC_ON || load_result == 1)
		return (uint16_t)level;
	(void)l1_agc_measured(c, used, level);
	return l1_agc_settled(&cal, level, early) ? l1_agc_power(c, used, level) : L1_SCAN_NONE;
}

uint8_t l1_agc_scan_rxlev(uint16_t mean) {
	return !AGC_ON || load_result == 1 ? l1_rxlev_of((int16_t)mean) : l1_agc_rxlev(mean);
}

uint16_t l1_agc_moved(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	unsigned int i = index_of(c);

	return i < L1HW_RF_CHANNELS && load_result != 1 ? l1_agc_next(&cal, c.band, i, used, level) : used;
}

uint16_t l1_agc_start(struct gsm_l1_channel c, uint16_t from) {
	return AGC_ON ? l1_agc_moved(c, from, cal.monitor_ref) : L1HW_RF_GAIN_INITIAL;
}

uint16_t l1_agc_power(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	unsigned int i = index_of(c);

	return i < L1HW_RF_CHANNELS ? (uint16_t)l1_agc_power_x8(&cal, c.band, i, used, level) : 1000u;
}

bool l1_agc_on(void) {
	return AGC_ON;
}
