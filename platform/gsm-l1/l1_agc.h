/* SPDX-License-Identifier: MIT */
/*
 * Receive gain control from the phone's own calibration (doc/hw/gsm-l1-calibration.md facts 2-5,
 * gsm-l1-rf.md facts 11-13): EELITE 55 (range and band offsets), 56 (channel corrections), 58
 * (PGA steps) and 285 (range thresholds and the monitor reference), and the stock's rule that
 * moves a channel's gain state after each measurement (A0B220FE). The parser is pure, for the
 * host tests; l1_agc.c holds the per-channel states.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <siegsm/port/l1hw.h>


#define L1_AGC_RANGES 3u
#define L1_AGC_STEPS  46u /* PGA steps 0..45 */
#define L1_AGC_POWER_MAX 1000 /* -125 dBm in dB x 8, the floor of a reading */

enum l1_agc_block { L1_AGC_B55, L1_AGC_B56, L1_AGC_B58, L1_AGC_B285, L1_AGC_BLOCKS };

/* EELITE block ids and the version each must carry. */
extern const uint16_t l1_agc_block_id[L1_AGC_BLOCKS];
#define L1_AGC_VERSION 16u

struct l1_agc_src {
	const uint8_t *data;
	uint32_t size;
	uint8_t version;
	bool found;
};

/* EELITE 299. All four stock loaders default to P/E-GSM, DCS and PCS.
 * See doc/hw/gsm-l1-calibration.md. GSM 850 requires an explicit bit. */
static inline uint16_t l1_band_mask(const struct l1_agc_src *src) {
	if (!src->found || src->size < 2)
		return 0x1Bu;
	return src->data[0] | (uint16_t)src->data[1] << 8;
}

struct l1_agc_band {
	int16_t band_offset;
	int16_t range_offset[L1_AGC_RANGES];
	int16_t r0_enter, r0_leave, r2_leave, r2_enter;
};

struct l1_agc_cal {
	bool hd165;
	bool ok;
	uint8_t bad_block; /* the first block that failed, when !ok (an enum l1_agc_block) */
	int16_t monitor_ref; /* EELITE 285's monitor offset - 800 */
	int16_t gain_x8[L1_AGC_STEPS];
	int8_t rows[11][L1_AGC_STEPS]; /* S68 block 58, independent of the source lifetime */
	unsigned int temp_raw;
	volatile uint8_t row; /* selected by the thread, read in the frame interrupt */
	struct l1_agc_band band[L1HW_RF_BANDS];
	int16_t corr[L1_AGC_RANGES][L1HW_RF_CHANNELS];
};

/*
 * Fills cal from the four blocks; 0 when all are present and sane, else -ENOENT or -EINVAL with
 * cal->bad_block set and cal holding nominal values (2 dB a step, no offsets, the range never
 * changes), which keep the receiver usable but leave levels uncalibrated.
 */
int l1_agc_parse(enum l1hw_rf_tx_layout layout,
        const struct l1_agc_src src[L1_AGC_BLOCKS], struct l1_agc_cal *cal);

/* S68 AMC channel 3, tenths of a kelvin. */
void l1_agc_temperature_dk(struct l1_agc_cal *cal, int dk);

/* The scan index of a band's n-th calibration position (E-GSM first in GSM900, as EELITE 56). */
unsigned int l1_agc_position_index(uint8_t band, unsigned int pos);

/* The received power at a gain state for a monitor level (quarter dB), in -dBm x 8, 0..1000. */
int32_t l1_agc_power_x8(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                        int16_t level);
/* The gain state the stock moves to after a reading at state (A0B220FE). */
uint16_t l1_agc_next(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                     int16_t level);
enum l1_agc_use { L1_AGC_IDLE, L1_AGC_MEAN, L1_AGC_SCAN_LATE };
uint16_t l1_agc_next_for(const struct l1_agc_cal *cal, uint8_t band, unsigned int index,
        uint16_t state, int16_t level, enum l1_agc_use use);
/* Whether a scan's reading counts in its channel's mean (A0B227D6): near the reference, more
 * strictly in the first two passes, while the gains move. All do without a calibration. */
bool l1_agc_settled(const struct l1_agc_cal *cal, int16_t level, bool early);
/* RXLEV (0..63) of a power in -dBm x 8. */
uint8_t l1_agc_rxlev(int32_t power_x8);

/*
 * The transmit calibration (gsm-l1-calibration.md facts 18-23, 30): EELITE 1-3 (APC DAC tables, GSM
 * 900, DCS 1800, PCS 1900; 0x334 or 0x19A bytes), 4 (GSM 850's, optional: without it that band
 * doesn't transmit), 5 (PCL to ramp profile), 6 (ramp profiles), 7 (channel corrections), 15
 * (correction thresholds), all version 'K', and on chips with AM control, 27 (version 1).
 * Transmitting is allowed only when all are present with the stock's sizes and every profile
 * block 5 names for the three bands is in block 6. 0, else -ENOENT or -EINVAL with *bad the
 * index of the block at fault in l1_tx_block_id (l1_txpwr.c).
 */
#define L1_TX_BLOCKS 10u
extern const uint16_t l1_tx_block_id[L1_TX_BLOCKS];
int l1_tx_cal_check(enum l1hw_rf_tx_layout layout,
        const struct l1_agc_src src[L1_TX_BLOCKS], unsigned int *bad);
