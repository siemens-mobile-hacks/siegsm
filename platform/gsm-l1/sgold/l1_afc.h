/* SPDX-License-Identifier: MIT */
/*
 * The SGOLD's 26 MHz crystal (doc/hw/gsm-l1-sgold.md, "The crystal"): the model of its error over the
 * temperature (EEFULL 5006), the AFC value for a correction, and the stock's loop from the DSP's
 * frequency words. Pure, for the host tests; l1_afc.c reads the block and the temperature.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define L1_AFC_MODEL_ID   5006u /* EEFULL, version 0, 34 bytes */
#define L1_AFC_MODEL_SIZE 34u
#define L1_AFC_DEFAULT    0x4800u /* the stock's value before the model's */

enum l1_afc_status {
	L1_AFC_OK,
	L1_AFC_NOT_READ,
	L1_AFC_NO_MODEL,  /* EEFULL 5006 missing */
	L1_AFC_BAD_MODEL, /* its version, size or slopes */
	L1_AFC_NO_TEMP,   /* no board temperature */
	L1_AFC_STATUSES
};

struct l1_afc_cal {
	int32_t low, high; /* the DAC's slope below and above the break point */
	int32_t brk;
	int32_t a, s;
	int offset; /* of the temperature */
};

/* data as l1hw_cal_eefull() read it. */
enum l1_afc_status l1_afc_parse(const uint8_t *data, uint32_t size, uint8_t version, struct l1_afc_cal *cal);

/* The crystal's error at a board temperature (0.1 K), and the AFC value (15 bits) that takes an
 * error out. */
int32_t l1_afc_model(const struct l1_afc_cal *cal, int dk);
uint16_t l1_afc_value(const struct l1_afc_cal *cal, int32_t f);

/* The states' numbers are the SGOLD2's; the stock's modes on this chip are in brackets. */
#define L1_AFC_TRACK_SEARCH    0x0Bu
#define L1_AFC_TRACK_IDLE      0x0Du /* [5] */
#define L1_AFC_TRACK_ACCESS    0x0Eu /* [2] */
#define L1_AFC_TRACK_TRAFFIC   0x0Fu /* [1] */
#define L1_AFC_TRACK_DEDICATED 0x10u /* [3] */
#define L1_AFC_TRACK_PACKET    0x11u /* [6] */

#define L1_AFC_MEAN 16u
struct l1_afc_track {
	int32_t f;         /* the correction */
	int32_t integral;
	int32_t restart;   /* the integral a mode starts with: the mean of L1_AFC_MEAN earlier ones */
	int32_t sum;       /* the words since the last update */
	uint16_t count, hq; /* them, and those of quality above 0x13F */
	int16_t x, x1, x2; /* the last measurements */
	uint16_t samples;  /* x's words */
	int16_t k;         /* the last interval */
	int16_t holdoff;
	int16_t left;      /* updates left at this step of the schedule */
	uint8_t index;     /* the schedule's step */
	uint8_t first;     /* the step after step 0 */
	uint8_t state, band, n;
	bool fresh;        /* no update in this mode yet */
	bool bad;          /* the last traffic interval had too few good words */
	uint8_t credit;    /* updates that keep a search from starting at the model's value, at most 3 */
	int16_t mean[L1_AFC_MEAN];
	uint8_t mean_at, mean_skip;
};

void l1_afc_track_init(struct l1_afc_track *t);
/* A search starts, with the model's correction. */
void l1_afc_track_search(struct l1_afc_track *t, uint8_t band, int32_t model);
/* An FCCH's frequency word. */
void l1_afc_track_sync(struct l1_afc_track *t, int16_t word);
/* A mode begins; n the paging period in multiframes. */
void l1_afc_track_enter(struct l1_afc_track *t, uint8_t state, uint8_t band, uint8_t n);
/* A received burst's word: all, or only those of a quality above least. */
void l1_afc_track_burst(struct l1_afc_track *t, int16_t word, uint16_t quality, uint16_t least);
/* The update after an interval of k frames; k_prev the one before in the idle camp. */
void l1_afc_track_update(struct l1_afc_track *t, int16_t k, int16_t k_prev);

/* A burst's frequency word: fresh and with a usable level word, as the stock takes it, and the value
 * that marks it taken. */
bool l1_afc_word_fresh(uint16_t freq, uint16_t level);
uint16_t l1_afc_word_taken(uint16_t freq);
