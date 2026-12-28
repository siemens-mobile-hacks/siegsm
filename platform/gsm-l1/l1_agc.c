/* SPDX-License-Identifier: MIT */
/*
 * The receive gains of layer 1 (l1_agc.h): every channel has a gain state, the stock's start-up
 * one at first, moved by each of its measurements as the stock moves it, and the windows that
 * receive or measure it take that state. The calibration comes from the phone's own EELITE.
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
	uint16_t mask = l1_band_mask(&src);
	/* The S68 has neither GSM 850 channels nor GSM 850 power calibration. */
	return l1hw_rf_tx_layout() == L1HW_RF_TX_S68 ? mask & 0x1Bu : mask;
}

void l1_agc_load(void) {
	struct l1_agc_src src[L1_AGC_BLOCKS];

	for (unsigned int i = 0; i < L1HW_RF_CHANNELS; i++)
		gain[i] = L1HW_RF_GAIN_INITIAL;
	if (!AGC_ON || load_result != 1)
		return;
	l1_find_blocks(l1_agc_block_id, L1_AGC_BLOCKS, src, agc_copy);
	load_result = l1_agc_parse(l1hw_rf_tx_layout(), src, &cal);
}

void l1_agc_temperature(int dk) {
	l1_agc_temperature_dk(&cal, dk);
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

static uint8_t measured(struct gsm_l1_channel c, uint16_t used, int16_t level, enum l1_agc_use use) {
	unsigned int i = index_of(c);

	if (!AGC_ON || i >= L1HW_RF_CHANNELS || load_result == 1)
		return l1_rxlev_of(level);
	if (gain[i] == used) /* else the window ran before the last move (A0B220FE) */
		gain[i] = l1_agc_next_for(&cal, c.band, i, used, level, use);
	return l1_agc_rxlev(l1_agc_power_x8(&cal, c.band, i, used, level));
}

uint8_t l1_agc_measured(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	return measured(c, used, level, L1_AGC_IDLE);
}

uint8_t l1_agc_mean(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	return measured(c, used, level, L1_AGC_MEAN);
}

uint16_t l1_agc_scanned(struct gsm_l1_channel c, uint16_t used, int16_t level, bool early) {
	if (level < 0)
		return L1_SCAN_NONE;
	if (!AGC_ON || load_result == 1)
		return (uint16_t)level;
	(void)measured(c, used, level, early ? L1_AGC_IDLE : L1_AGC_SCAN_LATE);
	if (!l1_agc_settled(&cal, level, early))
		return L1_SCAN_NONE;
	uint16_t power = l1_agc_power(c, used, level);
	if (cal.hd165 && (l1_agc_gain(c) & 0xBFu) == 0xADu)
		power -= 2 * (level - cal.monitor_ref);
	return power;
}

uint8_t l1_agc_scan_rxlev(uint16_t mean) {
	return !AGC_ON || load_result == 1 ? l1_rxlev_of((int16_t)mean) : l1_agc_rxlev(mean);
}

uint16_t l1_agc_moved(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	unsigned int i = index_of(c);

	return i < L1HW_RF_CHANNELS && load_result != 1 ? l1_agc_next_for(&cal, c.band, i, used, level, L1_AGC_MEAN) : used;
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
