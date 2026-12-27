/* SPDX-License-Identifier: MIT */
/* The transmit calibration's blocks on the SGOLD (gsm-l1-sgold.md, "Transmit power": the stock's
 * loaders A137BC80 and A137BAD4, rf_get_tx_power_ramp A137BD76 in S65v58). */
#include <errno.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_txpwr.h"

enum { TX_APC, TX_MAP = L1_TXPWR_BANDS, TX_RAMP, TX_MAP_PMB, TX_RAMP_PMB, TX_CHAN };

const uint16_t l1_tx_block_id[L1_TX_BLOCKS] = {1, 2, 167, 230, 300, 301, 302, 303, 297};

#define APC_DACS 174u
#define MAP_SIZE 0x100u

int l1_txpwr_parse(
        const struct l1_agc_src src[L1_TX_BLOCKS], struct l1_txpwr_cal *cal, unsigned int *bad) {
	/* The PMB6270's state of each 10 K. */
	static const uint8_t STATES[16] = {0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3};
	/* Temperature low, high and step (0.1 K), battery's (mV): in the stocks' code, not in EELITE. */
	static const uint16_t HITACHI[6] = {2830, 3180, 10, 3600, 3900, 50};
	static const uint16_t PMB6270[6] = {2580, 2680, 10, 3600, 3900, 50};
	bool pmb = l1hw_rf_chip() == L1HW_RF_PMB6270;
	const struct l1_agc_src *map = &src[pmb ? TX_MAP_PMB : TX_MAP];
	const struct l1_agc_src *ramp = &src[pmb ? TX_RAMP_PMB : TX_RAMP], *chan = &src[TX_CHAN];

	memset(cal, 0, sizeof(*cal));
	cal->apc_dacs = APC_DACS;
	cal->temp_states = pmb ? 4u : 3u;
	cal->temp_map = pmb ? STATES : NULL;
	memcpy(cal->thresh, pmb ? PMB6270 : HITACHI, sizeof(cal->thresh));
	for (const struct l1_agc_src *s = map;; s = s == map ? ramp : chan) {
		*bad = (unsigned int)(s - src);
		if (!s->found || !s->data)
			return -ENOENT;
		if (s->version > 1u || (s == map && s->size != MAP_SIZE) ||
		        (s == ramp && (s->size < L1_TXPWR_PROFILE_BYTES || s->size % L1_TXPWR_PROFILE_BYTES)) ||
		        (s == chan && s->size < (pmb ? 2u : 1u) * L1_TXPWR_CHANNELS))
			return -EINVAL;
		if (s == chan)
			break;
	}
	cal->map = map->data;
	cal->map_size = map->size;
	cal->prof = ramp->data;
	cal->profiles = ramp->size / L1_TXPWR_PROFILE_BYTES;
	cal->chan = chan->data + (pmb ? L1_TXPWR_CHANNELS : 0u);
	cal->chan_size = L1_TXPWR_CHANNELS;

	int err = -ENOENT;

	for (unsigned int b = 0; b < L1_TXPWR_BANDS; b++) {
		const struct l1_agc_src *s = &src[TX_APC + b];

		if (!s->found || !s->data)
			continue;
		*bad = TX_APC + b;
		if (s->version != 1u || s->size != 2u * APC_DACS)
			return -EINVAL;
		*bad = (unsigned int)(map - src);
		for (unsigned int pcl = 0; pcl < L1_TXPWR_PCLS; pcl++) {
			const uint8_t *e = map->data + 2u * (b * L1_TXPWR_PCLS + l1_txpwr_pcl((uint8_t)b, (uint8_t)pcl));

			if (L1_TXPWR_PROFILE(e[0] | e[1] << 8) >= cal->profiles)
				return -EINVAL;
		}
		cal->apc[b] = s->data;
		cal->apc_size[b] = s->size;
		err = 0;
	}
	if (err) {
		*bad = TX_APC;
		return err;
	}
	*bad = 0;
	cal->ok = true;
	return 0;
}

int l1_tx_cal_check(const struct l1_agc_src src[L1_TX_BLOCKS], unsigned int *bad) {
	struct l1_txpwr_cal cal;

	return l1_txpwr_parse(src, &cal, bad);
}
