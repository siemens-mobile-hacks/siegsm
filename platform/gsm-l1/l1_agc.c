/* SPDX-License-Identifier: MIT */
/*
 * The receive gains of layer 1 (l1_agc.h): every channel has a gain state, the stock's start-up
 * one at first, moved by each of its measurements as the stock moves it, and the windows that
 * receive or measure it take that state. The calibration comes from the phone's own EELITE.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_agc.h"
#include "l1_internal.h"

static struct l1_agc_cal cal;
static uint16_t gain[L1HW_RF_CHANNELS];
static int load_result = 1; /* 1: not loaded yet */
static struct l1_agc_pace pace[2]; /* the serving cell's and the other carriers' means */

#define AGC_ON l1hw_agc_enabled()

static uint8_t agc_copy[L1_AGC_BLOCKS][L1HW_CAL_INLINE_MAX]; /* small blocks the index holds itself */

bool l1_find_blocks(const uint16_t *ids, unsigned int n, struct l1_agc_src *src,
                    uint8_t (*copy)[L1HW_CAL_INLINE_MAX]) {
	bool sure = true;

	memset(src, 0, sizeof(*src) * n);
	for (unsigned int b = 0; b < n; b++) {
		struct l1hw_cal_block e;

		int ret = l1hw_cal_eelite(ids[b], &e);

		if (ret != 0) {
			sure = sure && ret != -EAGAIN;
			continue;
		}
		const uint8_t *data = e.data;

		if (data == e.inline_data) {
			memcpy(copy[b], e.inline_data, L1HW_CAL_INLINE_MAX);
			data = copy[b];
		}
		src[b] = (struct l1_agc_src){data, e.size, e.version, true};
	}
	return sure;
}

uint16_t gsm_l1_band_mask(void) {
	static const uint16_t ids[2] = {299, 230};
	struct l1_agc_src src[2];
	uint8_t copy[2][L1HW_CAL_INLINE_MAX];

	l1_find_blocks(ids, 2, src, copy);
	return l1_usable_bands(&src[0], &src[1]) & l1_agc_chip_bands();
}

void l1_agc_load(void) {
	struct l1_agc_src src[L1_AGC_BLOCKS];

	for (unsigned int i = 0; i < L1HW_RF_CHANNELS; i++)
		gain[i] = L1HW_RF_GAIN_INITIAL;
	if (!AGC_ON || load_result != 1)
		return;
	bool sure = l1_find_blocks(l1_agc_block_id, L1_AGC_BLOCKS, src, agc_copy);
	int ret = l1_agc_parse(src, &cal);

	if (sure || ret == 0)
		load_result = ret;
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

void l1_agc_pace_start(void) {
	pace[0] = pace[1] = L1_AGC_PACE_START;
}

void l1_agc_temperature(int err, int dk) {
	if (err == 0 && load_result != 1)
		l1_agc_temperature_dk(&cal, dk);
}

static uint8_t measured(struct gsm_l1_channel c, uint16_t used, int16_t level, enum l1_agc_use use) {
	unsigned int i = index_of(c);

	if (!AGC_ON || i >= L1HW_RF_CHANNELS || load_result == 1)
		return l1_rxlev_of(level);
	if (gain[i] == used) /* else the window ran before the last move (A0B220FE) */
		gain[i] = l1_agc_next_for(&cal, c.band, i, used, level, use, &pace[0]);
	return l1_agc_rxlev(l1_agc_power_x8(&cal, c.band, i, used, level));
}

uint8_t l1_agc_measured(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	return measured(c, used, level, l1.dm || l1_pdch_busy() ? L1_AGC_CHANNEL : L1_AGC_IDLE);
}

uint8_t l1_agc_mean(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	return measured(c, used, level, L1_AGC_MEAN);
}

uint16_t l1_agc_scanned(struct gsm_l1_channel c, uint16_t used, int16_t level, bool early) {
	if (level < 0)
		return L1_SCAN_NONE;
	if (!AGC_ON || load_result == 1)
		return (uint16_t)level;
	(void)measured(c, used, level, early ? L1_AGC_SCAN_EARLY : L1_AGC_SCAN_LATE);
	if (!l1_agc_settled(&cal, level, early))
		return L1_SCAN_NONE;
	return (uint16_t)(l1_agc_power(c, used, level) + l1_agc_scan_correction(&cal, l1_agc_gain(c), level));
}

uint8_t l1_agc_scan_rxlev(uint16_t mean) {
	return !AGC_ON || load_result == 1 ? l1_rxlev_of((int16_t)mean) : l1_agc_rxlev(mean);
}

uint16_t l1_agc_moved(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	unsigned int i = index_of(c);

	return i < L1HW_RF_CHANNELS && load_result != 1 ? l1_agc_next_for(&cal, c.band, i, used, level, L1_AGC_MEAN, &pace[1]) : used;
}

uint16_t l1_agc_start(struct gsm_l1_channel c, uint16_t from) {
	pace[1] = L1_AGC_PACE_START;
	return AGC_ON ? l1_agc_moved(c, from, cal.monitor_ref) : L1HW_RF_GAIN_INITIAL;
}

uint16_t l1_agc_power(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	unsigned int i = index_of(c);

	return i < L1HW_RF_CHANNELS ? (uint16_t)l1_agc_power_x8(&cal, c.band, i, used, level) : 1000u;
}

bool l1_agc_on(void) {
	return AGC_ON;
}
