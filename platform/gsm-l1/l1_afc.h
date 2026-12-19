/* SPDX-License-Identifier: MIT */
/*
 * The AFC start value the stock's way (doc/hw/gsm-l1-rf.md facts 23 and 27-33): the VCXO's
 * frequency correction from the phone's oscillator model (EEFULL 5439) at the VCXO temperature,
 * mapped to an AFCVAL through the phone's curve (EELITE 306), or the fixed value EEFULL 5437
 * selects. The parser and the evaluation are pure, for the host tests; l1_afc.c reads the blocks
 * and the temperature.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define L1_AFC_MODEL_ID   5439u /* EEFULL, version 1, 0x5C bytes */
#define L1_AFC_STATE_ID   5437u /* EEFULL, version 1, 200 bytes, optional */
#define L1_AFC_CURVE_ID   306u  /* EELITE, version 1, 0xDC bytes */
#define L1_AFC_MODEL_SIZE 0x5Cu
#define L1_AFC_STATE_SIZE 200u
#define L1_AFC_CURVE_SIZE 0xDCu
#define L1_AFC_POINTS_MAX 50u
#define L1_AFC_DEFAULT    0x4800u /* the stock's value before the model's (fact 4) */

struct l1_afc_src {
	const uint8_t *data;
	uint32_t size;
	uint8_t version;
	bool found;
};

enum l1_afc_status {
	L1_AFC_OK,
	L1_AFC_NOT_READ,
	L1_AFC_NO_MODEL,  /* EEFULL 5439 missing */
	L1_AFC_BAD_MODEL, /* EEFULL 5439's version or size, or its reference frequency */
	L1_AFC_BAD_STATE, /* EEFULL 5437's version or size */
	L1_AFC_NO_CURVE,  /* EELITE 306 missing */
	L1_AFC_BAD_CURVE, /* EELITE 306's version, size, point count or order */
	L1_AFC_FALLING,   /* EELITE 306 with falling frequencies: the stock's other search, not known */
	L1_AFC_NO_TEMP,   /* no VCXO temperature */
	L1_AFC_STATUSES
};

struct l1_afc_cal {
	int16_t scale;  /* AFC steps per ppm, 4 x the reference frequency / 10^6 */
	int16_t ref_dc; /* the model's reference temperature, 0.1 C (the learning's, unused here) */
	int32_t c[4];   /* the cubic's coefficients */
	uint8_t mode;   /* EEFULL 5437's output mode: 0 and 1 the curve, 2 and 3 the fixed value */
	uint16_t fixed; /* EEFULL 5437's fixed AFCVAL */
	unsigned int n; /* curve points */
	uint16_t pnm[L1_AFC_POINTS_MAX];
	int16_t f64[L1_AFC_POINTS_MAX]; /* frequency / 64 */
};

/* Fills cal from the three blocks; L1_AFC_OK or why the start value stays L1_AFC_DEFAULT. */
enum l1_afc_status l1_afc_parse(const struct l1_afc_src *model, const struct l1_afc_src *state,
        const struct l1_afc_src *curve, struct l1_afc_cal *cal);

/* The model's frequency correction at the VCXO temperature dc (0.1 C), in the curve's unit. */
int32_t l1_afc_model(const struct l1_afc_cal *cal, int16_t dc);

/* The AFCVAL (15 bits, without the output enable) for a correction; l1_afc_curve() the curve's
 * whatever the output mode. */
uint16_t l1_afc_value(const struct l1_afc_cal *cal, int32_t f);
uint16_t l1_afc_curve(const struct l1_afc_cal *cal, int32_t f);

/*
 * The Bright 6PLA's crystal sub-range (R7 bits 19:14), the E71 stock's AFC output 2
 * (doc/hw/gsm-l1-rf-bright6pla.md facts 15 and 25-27): EELITE 307 gives the frequency step of one
 * sub-range and a window for the AFCVAL, EEFULL 5436 the sub-ranges allowed, the one the curve
 * was calibrated at and the one to start at. Every correction is moved by (sub-range − calibrated)
 * × step before the curve. While camped, the AFCVAL's slow mean is watched: once it has settled
 * outside the window, the sub-range moves one step toward it, once per radio start.
 */
#define L1_SUBRANGE_STEP_ID   307u  /* EELITE, version 1, 12 bytes */
#define L1_SUBRANGE_RANGE_ID  5436u /* EEFULL, version 1, 20 bytes */
#define L1_SUBRANGE_STEP_SIZE 12u
#define L1_SUBRANGE_RANGE_SIZE 20u
#define L1_SUBRANGE_START_AT  0x12u /* 5436's sub-range to start at, u16: the field a move writes */
#define L1_SUBRANGE_SETTLED   510u /* the mean's updates before it may move the sub-range */
#define L1_SUBRANGE_MEAN_DIV  50   /* the mean takes 1/50 of each difference */

enum l1_subrange_status {
	L1_SUBRANGE_OK,
	L1_SUBRANGE_OFF,       /* not the Bright 6PLA */
	L1_SUBRANGE_NO_STEP,   /* EELITE 307 missing or refused */
	L1_SUBRANGE_NO_RANGE,  /* EEFULL 5436 missing or refused */
	L1_SUBRANGE_NO_CURVE,  /* EELITE 306 (its reference frequency) missing or refused */
	L1_SUBRANGE_STATUSES
};

struct l1_subrange_cal {
	int32_t step;          /* one sub-range in the curve's unit (frequency x 64) */
	uint16_t window_low;   /* the AFCVAL window (EELITE 307 +4, +6) */
	uint16_t window_high;
	int16_t temp_low_dc;   /* EELITE 307 +8 x 10: the lowest temperature a move takes (0.1 C) */
	uint16_t low, high;    /* EEFULL 5436 +0C, +0E: the sub-ranges allowed */
	uint16_t calibrated;   /* +10: the sub-range the curve holds */
	uint16_t start;        /* +12: the sub-range to start at */
};

/* EELITE 307, EEFULL 5436 and the curve's EELITE 306 (its u32 reference frequency at 0x0C) with
 * the stock's checks. */
enum l1_subrange_status l1_subrange_parse(const struct l1_afc_src *step,
        const struct l1_afc_src *range, const struct l1_afc_src *curve, struct l1_subrange_cal *cal);

/* What the sub-range adds to a correction: (sub-range − calibrated) × step. */
int32_t l1_subrange_offset(const struct l1_subrange_cal *cal, uint16_t subrange);

/*
 * The camp's watch of the AFCVAL. reset at the radio's start; track_camp(true) when a camp starts
 * (the mean restarts from the value then), camp(false) when it ends; update for every AFC
 * measurement with the AFCVAL then and the last temperature (have_temp false: none yet). It
 * returns the sub-range for the next radio start: subrange, or one step from it when it moves.
 */
struct l1_subrange_track {
	int32_t mean;   /* AFCVAL x 1024, after a (re)start the plain AFCVAL, as the stock's */
	uint16_t age;   /* updates since the (re)start, at most L1_SUBRANGE_SETTLED */
	bool camped;
	bool moved;     /* the one move of this radio start is spent */
};
void l1_subrange_reset(struct l1_subrange_track *t);
void l1_subrange_track_camp(struct l1_subrange_track *t, bool camped, uint16_t afcval);
uint16_t l1_subrange_update(struct l1_subrange_track *t, const struct l1_subrange_cal *cal,
        uint16_t subrange, uint16_t afcval, bool have_temp, int16_t temp_dc);
