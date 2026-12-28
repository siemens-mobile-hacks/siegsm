/* SPDX-License-Identifier: MIT */
/* The transmit calibration's blocks on the SGOLD2 (doc/hw/gsm-l1-calibration.md facts 18-23, 30). */
#include <errno.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_txpwr.h"

enum {
	TX_APC1,
	TX_APC2,
	TX_APC3,
	TX_APC4,
	TX_PCL,
	TX_RAMP,
	TX_CHAN,
	TX_THRESH,
	TX_AMLOOP,
	TX_FIXED
};

const uint16_t l1_tx_block_id[L1_TX_BLOCKS] = {1, 2, 3, 4, 5, 6, 7, 15, 27, 28};

#define TX_VERSION    0x4Bu /* 'K' */
#define L1_TXPWR_APC_DACS 205u
#define MAP_MOD       0x100u
#define CHAN_MOD      0x3CCu
#define AM_LOOP_PAIRS 0x0Cu /* block 27: the pairs' offset (gsm-l1-rf.md fact 25) */

static uint16_t u16(const uint8_t *p) {
	return (uint16_t)(p[0] | p[1] << 8);
}

static bool size_ok(unsigned int b, uint32_t size) {
	switch (b) {
		case TX_APC1:
		case TX_APC2:
		case TX_APC3:
		case TX_APC4:
			return size == 4u * L1_TXPWR_APC_DACS || size == 2u * L1_TXPWR_APC_DACS;
		case TX_PCL:
			return size == 0x100u || size == 0x200u || size == 0x400u;
		case TX_RAMP:
			return size >= L1_TXPWR_PROFILE_BYTES && size % L1_TXPWR_PROFILE_BYTES == 0;
		case TX_CHAN:
			return size == CHAN_MOD || size == L1_TXPWR_CHAN_SET || size == 2u * L1_TXPWR_CHAN_SET;
		case TX_THRESH:
			return size == 12u;
		default:
			return size == 28u;
	}
}

/* Whether every sensor state gives the map's word v a whole ramp: 0, or the block at fault. */
static unsigned int ramps_ok(const struct l1_txpwr_cal *cal, uint16_t v) {
	unsigned int first = L1_TXPWR_PROFILE(v), battery = v & L1_TXPWR_MAP_BATTERY,
	             temperature = v & L1_TXPWR_MAP_TEMPERATURE;
	unsigned int last = first + (battery ? temperature ? 8u : 2u : temperature ? 2u : 0u);

	if (last >= cal->profiles || last > 0xFFFu)
		return TX_PCL;
	for (unsigned int i = first * L1_TXPWR_PROFILE_BYTES; i < (last + 1u) * L1_TXPWR_PROFILE_BYTES; i++)
		if (cal->prof[i] >= L1_TXPWR_APC_DACS)
			return TX_RAMP;
	return 0;
}

int l1_txpwr_parse(
        const struct l1_agc_src src[L1_TX_BLOCKS], struct l1_txpwr_cal *cal, unsigned int *bad) {
	bool hd165 = l1hw_rf_tx_layout() == L1HW_RF_TX_S68;

	memset(cal, 0, sizeof(*cal));
	cal->apc_dacs = L1_TXPWR_APC_DACS;
	cal->temp_states = 3;
	for (unsigned int b = 0; b < L1_TX_BLOCKS; b++) {
		*bad = b;
		if (hd165 && (b == TX_AMLOOP || b == TX_FIXED))
			continue;
		if (hd165 && ((b == TX_PCL && src[b].size > L1_TXPWR_MAP_SET) ||
		                     (b == TX_CHAN && src[b].size > L1_TXPWR_CHAN_SET)))
			return -EINVAL;
		if (!src[b].found || !src[b].data) {
			/* GSM 850: the band doesn't transmit (fact 25); block 28: the sensors decide */
			if (b == TX_APC4 || b == TX_FIXED)
				continue;
			return -ENOENT;
		}
		if (b == TX_FIXED) { /* any version, as the stock */
			if (src[b].size < 2u)
				return -EINVAL;
			cal->fixed = true;
			cal->fixed_high = src[b].data[0] != 0;
			cal->fixed_set = src[b].data[1];
			continue;
		}
		if (src[b].version != (b == TX_AMLOOP ? 1u : TX_VERSION) || !size_ok(b, src[b].size))
			return -EINVAL;
	}
	for (unsigned int band = 0; band < L1_TXPWR_BANDS; band++) {
		if (hd165 && band == L1HW_RF_GSM850)
			continue;
		cal->apc[band] = src[TX_APC1 + band].found ? src[TX_APC1 + band].data : NULL;
		cal->apc_size[band] = cal->apc[band] ? src[TX_APC1 + band].size : 0;
	}
	cal->map = src[TX_PCL].data;
	cal->map_size = src[TX_PCL].size;
	cal->prof = src[TX_RAMP].data;
	cal->profiles = src[TX_RAMP].size / L1_TXPWR_PROFILE_BYTES;
	cal->chan = src[TX_CHAN].data;
	cal->chan_size = src[TX_CHAN].size;
	cal->two_sets = cal->map_size == 2u * L1_TXPWR_MAP_SET;
	/* Two sets need the channel block of two sets too, or the stock keeps to set 0 (fact 30). */
	if (cal->chan_size != 2u * L1_TXPWR_CHAN_SET)
		cal->two_sets = false;
	for (unsigned int i = 0; i < 6; i++)
		cal->thresh[i] = u16(src[TX_THRESH].data + 2 * i);
	for (unsigned int i = 0; i < 4 && !hd165; i++) {
		cal->am_loop[i][0] = u16(src[TX_AMLOOP].data + AM_LOOP_PAIRS + 4 * i);
		cal->am_loop[i][1] = u16(src[TX_AMLOOP].data + AM_LOOP_PAIRS + 4 * i + 2);
	}

	/* The other phones report such thresholds and send at state 0 (l1_tx_temperature()). */
	*bad = TX_THRESH;
	for (unsigned int i = 0; i < 6u && hd165; i += 3)
		if (cal->thresh[i + 1] <= cal->thresh[i] + 2u * cal->thresh[i + 2])
			return -EINVAL;

	*bad = TX_PCL;
	for (uint32_t e = 0; e < cal->map_size / 2u; e++) {
		uint16_t v = u16(cal->map + 2 * e);

		if ((e / L1_TXPWR_PCLS) % L1_TXPWR_BANDS >= 3u)
			continue;
		if (L1_TXPWR_PROFILE(v) >= cal->profiles)
			return -EINVAL;
		if (hd165 && e < MAP_MOD / 2u && ramps_ok(cal, v)) {
			*bad = ramps_ok(cal, v);
			return -EINVAL;
		}
	}
	*bad = 0;
	cal->ok = true;
	return 0;
}

int l1_tx_cal_check(const struct l1_agc_src src[L1_TX_BLOCKS], unsigned int *bad) {
	struct l1_txpwr_cal cal;

	return l1_txpwr_parse(src, &cal, bad);
}
