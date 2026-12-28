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


#define L1_AGC_POWER_MAX 1000 /* -125 dBm in dB x 8, the floor of a reading */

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

/* A phone without GSM 850's power table (EELITE 230) could not transmit there: the band is off. */
static inline uint16_t l1_usable_bands(const struct l1_agc_src *bands, const struct l1_agc_src *gsm850) {
	uint16_t mask = l1_band_mask(bands);

	return gsm850->found ? mask : (uint16_t)(mask & ~0x20u);
}

#include "l1_agc_cal.h"

/*
 * Fills cal from the four blocks; 0 when all are present and sane, else -ENOENT or -EINVAL with
 * cal->bad_block set and cal holding nominal values (2 dB a step, no offsets, the range never
 * changes), which keep the receiver usable but leave levels uncalibrated.
 */
int l1_agc_parse(const struct l1_agc_src src[L1_AGC_BLOCKS], struct l1_agc_cal *cal);

/* The scan index of a band's n-th calibration position (E-GSM first in GSM900, as EELITE 56). */
unsigned int l1_agc_position_index(uint8_t band, unsigned int pos);
unsigned int l1_agc_positions(uint8_t band); /* how many a band has */

/* The received power at a gain state for a monitor level (quarter dB), in -dBm x 8, 0..1000. */
int32_t l1_agc_power_x8(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                        int16_t level);
/* The gain state the stock moves to after a reading at state (A0B220FE). */
uint16_t l1_agc_next(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                     int16_t level);
/*
 * The same with what the reading is for, which decides on the SGOLD how much of it counts: a
 * neighbour's monitor in the idle camp or beside a channel, a scan's passes, or the mean of a carrier's
 * bursts, whose pace the caller keeps.
 */
enum l1_agc_use {
	L1_AGC_IDLE,
	L1_AGC_CHANNEL,
	L1_AGC_SCAN_EARLY,
	L1_AGC_SCAN_LATE,
	L1_AGC_MEAN,
};
struct l1_agc_pace {
	uint8_t speed, count;
};
#define L1_AGC_PACE_START ((struct l1_agc_pace){.speed = 1})
uint16_t l1_agc_next_for(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                         int16_t level, enum l1_agc_use use, struct l1_agc_pace *pace);
/* The board's temperature in 0.1 K, for a calibration that depends on it. */
void l1_agc_temperature_dk(struct l1_agc_cal *cal, int dk);
/* What a scan adds to the power of a reading at level that left the channel at gain state. */
int32_t l1_agc_scan_correction(const struct l1_agc_cal *cal, uint16_t state, int16_t level);
/* The bands the transceiver has a calibration for, of EELITE 299's mask. */
uint16_t l1_agc_chip_bands(void);
/* Whether a scan's reading counts in its channel's mean (A0B227D6): near the reference, more
 * strictly in the first two passes, while the gains move. All do without a calibration. */
bool l1_agc_settled(const struct l1_agc_cal *cal, int16_t level, bool early);
/* RXLEV (0..63) of a power in -dBm x 8. */
uint8_t l1_agc_rxlev(int32_t power_x8);
