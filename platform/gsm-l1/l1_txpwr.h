/* SPDX-License-Identifier: MIT */
/*
 * Transmit power from the phone's own calibration, the stock's way (doc/hw/gsm-l1-calibration.md
 * facts 18-21, 30-38): the ordered power control level clamped to the band's range, the EELITE 5
 * map from it to a ramp profile (shifted by the temperature and battery states of block 15), the
 * profile's 16 rising and 16 falling APC DAC indices (block 6) turned into DAC values through the
 * band's APC table (blocks 1-4), and the top value corrected for the channel (block 7). Pure: no
 * hardware, no globals, for the host tests.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "l1_agc.h"
#include "l1_txpwr_cal.h"

#define L1_TXPWR_RAMP     16u  /* DAC values a ramp has, up and down */
#define L1_TXPWR_PCLS     32u
#define L1_TXPWR_BANDS    4u
#define L1_TXPWR_MAP_SET  0x200u /* the map's bytes: [set][modulation][band][pcl], u16 each */
#define L1_TXPWR_CHAN_SET 0x798u
#define L1_TXPWR_PROFILE_BYTES 32u
#define L1_TXPWR_PROFILE(v) ((v) & 0xFFFu) /* of a map's word */
#define L1_TXPWR_MAP_BATTERY     0x4000u /* the profile moves with the battery's state */
#define L1_TXPWR_MAP_TEMPERATURE 0x8000u
#define L1_TXPWR_CHANNELS 972u /* the stock's channel index (l1_txpwr_channel()) */

struct l1_txpwr_cal {
	bool ok;
	const uint8_t *apc[4]; /* per band, 0 when absent: the band doesn't transmit */
	uint32_t apc_size[4];
	unsigned int apc_dacs;    /* entries of an APC table (per modulation) */
	unsigned int temp_states; /* the temperature states the profiles have */
	const uint8_t *temp_map;  /* the state of each of the monitor's 16 steps, or NULL: its own */
	const uint8_t *map;
	uint32_t map_size;
	const uint8_t *prof;
	uint32_t profiles;
	const uint8_t *chan;
	uint32_t chan_size;
	uint16_t thresh[6]; /* block 15: temperature low, high, step (0.1 K); battery low, high, step
	                       (mV) */
	bool two_sets;      /* block 5 holds two sets: the slider and RF_ANT_DET pick one */
	bool fixed;         /* block 28 is there: it says the set and the nibble, not the sensors */
	bool fixed_high;
	uint8_t fixed_set;
	uint16_t am_loop[4][2]; /* block 27's four (a, b) pairs (l1hw_rf_am_loop()) */
};

/* The stock's checks of blocks 1-7, 15, 27 and 28 (facts 30, 48): 0, or -ENOENT/-EINVAL with *bad the index
 * in l1_tx_block_id. src as l1_tx_cal_check()'s. */
int l1_txpwr_parse(
        const struct l1_agc_src src[L1_TX_BLOCKS], struct l1_txpwr_cal *cal, unsigned int *bad);

/* The power control level the band can send (fact 31): GSM 900 and 850 5-19, DCS 1800 0-15 (29-31
 * to 0), PCS 1900 0-15 (22-31 to 0). band: enum l1hw_rf_band. */
uint8_t l1_txpwr_pcl(uint8_t band, uint8_t pcl);

/* One 2 dB step from cur towards target on the band (3GPP TS 45.008 4.7), both clamped first. */
uint8_t l1_txpwr_toward(uint8_t band, uint8_t cur, uint8_t target);

/* The stock's channel index of an ARFCN in a band (fact 34), or L1_TXPWR_CHANNELS. */
unsigned int l1_txpwr_channel(uint8_t band, uint16_t arfcn);

/* What a burst's ramp depends on besides the level. Block 28 (fact 48) replaces set and ant_det. */
struct l1_txpwr_cond {
	uint8_t set;  /* 0, or 1 with two sets (fact 35) */
	uint8_t temp; /* temperature (below temp_states) and battery states 0-2 (fact 33) */
	uint8_t battery;
	bool ant_det;         /* RF_ANT_DET high: the channel correction's high nibble */
	unsigned int channel; /* l1_txpwr_channel() */
};

struct l1_txpwr_ramp {
	uint16_t up[L1_TXPWR_RAMP];
	uint16_t down[L1_TXPWR_RAMP];
	uint16_t profile;
};

/* The GMSK ramp for a level (already clamped) on a band: 0, or -EINVAL when the band has no table
 * or a profile or index lies outside its block. */
int l1_txpwr_ramp(const struct l1_txpwr_cal *cal, uint8_t band, uint8_t pcl,
        const struct l1_txpwr_cond *c, struct l1_txpwr_ramp *out);

/*
 * The stock's threshold monitor (fact 33) on one reading: raw is the monitor's own state (0 at the
 * start, may exceed 2), thr low, high and step from block 15. Returns the new raw state; the ramp
 * takes it clamped to 2 (L1_TXPWR_STATE()). Thresholds the stock refuses leave raw unchanged.
 */
unsigned int l1_txpwr_monitor(unsigned int raw, int value, const uint16_t thr[3]);
#define L1_TXPWR_STATE(raw) ((uint8_t)((raw) > 2u ? 2u : (raw)))

static inline uint8_t l1_txpwr_temp_state(const struct l1_txpwr_cal *cal, unsigned int raw) {
	return cal->temp_map ? cal->temp_map[raw > 15u ? 15u : raw] : L1_TXPWR_STATE(raw);
}
