/* SPDX-License-Identifier: MIT */
/* The SGOLD2's receive calibration (l1_agc.h includes this file; gsm-l1-calibration.md facts 2-5). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <siegsm/port/l1hw.h>

#define L1_AGC_RANGES 3u
#define L1_AGC_STEPS  46u /* PGA steps 0..45 */
#define L1_AGC_ROWS   11u

enum l1_agc_block { L1_AGC_B55, L1_AGC_B56, L1_AGC_B58, L1_AGC_B285, L1_AGC_BLOCKS };

/* EELITE block ids and the version each must carry. */
extern const uint16_t l1_agc_block_id[L1_AGC_BLOCKS];
#define L1_AGC_VERSION 16u

struct l1_agc_band {
	int16_t band_offset;
	int16_t range_offset[L1_AGC_RANGES];
	int16_t r0_enter, r0_leave, r2_leave, r2_enter;
};

struct l1_agc_cal {
	bool hd165; /* the S68's HD155165BP: two ranges, the stepped rule */
	bool ok;
	uint8_t bad_block; /* the first block that failed, when !ok (an enum l1_agc_block) */
	int16_t monitor_ref; /* EELITE 285's monitor offset - 800 */
	int16_t gain_x8[L1_AGC_STEPS];
	int8_t rows[L1_AGC_ROWS][L1_AGC_STEPS]; /* the HD155165BP's block 58, one row a temperature */
	unsigned int temp_raw;                  /* the temperature monitor's state */
	volatile uint8_t row;                   /* set by the thread, read in the frame interrupt */
	struct l1_agc_band band[L1HW_RF_BANDS];
	int16_t corr[L1_AGC_RANGES][L1HW_RF_CHANNELS];
};
