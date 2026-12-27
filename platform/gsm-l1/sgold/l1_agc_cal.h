/* SPDX-License-Identifier: MIT */
/* The SGOLD's receive calibration (l1_agc.h includes this file; gsm-l1-sgold.md, "Receive gain"). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <siegsm/port/l1hw.h>

#define L1_AGC_ROW         56u /* EELITE 58: a temperature's row, signed bytes */
#define L1_AGC_ROWS        11u
#define L1_AGC_COMPRESSION 53u

enum l1_agc_block {
	L1_AGC_B55,
	L1_AGC_B56,
	L1_AGC_B57,
	L1_AGC_B58,
	L1_AGC_B144,
	L1_AGC_B285,
	L1_AGC_BLOCKS
};

/* EELITE block ids. */
extern const uint16_t l1_agc_block_id[L1_AGC_BLOCKS];

enum l1_agc_type {
	L1_AGC_STEPPED = 1, /* the Hitachi chips: 41 steps of 2 dB, two ranges */
	L1_AGC_RANGED = 2,  /* the PMB6270: four ranges, the step takes the calibration out */
};

/* Index r of an array of two: range 0 (the amplifier off) or range 1. */
struct l1_agc_cal {
	bool ok;
	uint8_t bad_block;   /* the first block that failed, when !ok (an enum l1_agc_block) */
	uint8_t type;        /* enum l1_agc_type */
	bool whole_mean;     /* the stocks for the HD155165BP */
	int16_t monitor_ref; /* the level a stepped gain aims at */
	const int8_t *rows;  /* the chip's part of block 58, or NULL */
	uint8_t row;
	int16_t band_offset[L1HW_RF_BANDS];
	int16_t range_offset[2][L1HW_RF_BANDS];
	/* Type 1: above which power the amplifier goes off, by the range now. Type 2: the first pair
	 * is the amplifier's, the second the 6 dB stage's, each by the bit now. */
	int16_t threshold[2][2][L1HW_RF_BANDS];
	int16_t wanted[2][L1HW_RF_BANDS]; /* type 2: range offset less the wanted gain, or 0 */
	int8_t corr[2][L1HW_RF_CHANNELS];
};
