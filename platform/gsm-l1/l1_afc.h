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

/* The model's slope at dc (A0BB2CCE's M+8, the drift predictor's; fact 51). */
int32_t l1_afc_slope(const struct l1_afc_cal *cal, int16_t dc);

/* The AFCVAL (15 bits, without the output enable) for a correction; l1_afc_curve() the curve's
 * whatever the output mode. */
uint16_t l1_afc_value(const struct l1_afc_cal *cal, int32_t f);
uint16_t l1_afc_curve(const struct l1_afc_cal *cal, int32_t f);

/*
 * The stock's AFC loop, algorithm 2 (doc/hw/gsm-l1-rf.md facts 36-43): the DSP's frequency words
 * (the FCCH's word 93 after a search, each received block's word 0x90 while camped: the carrier's
 * error in Hz) are summed until an update, which moves the correction by
 * (x * 64 * g1 + integral) / D with D = 64 * (band MHz / 26) and the gains of the state's
 * schedule. f is in the curve's unit (frequency x 64), like l1_afc_model()'s.
 */
#define L1_AFC_TRACK_SEARCH      0x0Bu /* the stock's state for a cell search (gain set 0) */
#define L1_AFC_TRACK_IDLE        0x0Du /* the idle camp (gain set 1), updated every paging period */
#define L1_AFC_TRACK_ACCESS      0x0Eu /* from the first access burst (set 2), every 51 frames */
#define L1_AFC_TRACK_TRAFFIC     0x0Fu /* a traffic channel (set 2), every 52 frames */
#define L1_AFC_TRACK_DEDICATED   0x10u /* an SDCCH (set 2), every 51 frames */
#define L1_AFC_TRACK_PACKET      0x11u /* the packet channel (set 2), every 52 frames */
#define L1_AFC_TRACK_BLOCK_CLAMP 2000  /* a block's word is clamped to this; a sync word is not */

/* A category of the packet channel's bursts (A0B21690). */
struct l1_afc_category {
	int32_t sum;
	uint16_t count, refused;
};

struct l1_afc_track {
	int32_t f;        /* the correction the last update gave (the stock's S+8) */
	int32_t integral; /* S+0x40 */
	int32_t rest;     /* S+0xC: what the last division by D left */
	int32_t sum;      /* the words since the last update */
	uint16_t count;
	uint16_t hq;      /* the words with quality >= 0x140 (the stock's count at +0x44) */
	bool fast;        /* 0x0F's step after ten words, until its first update */
	struct l1_afc_category good, other; /* the stock's categories 3 and 1; 0 is sum and count */
	int16_t x1, x2;   /* the last two measurements */
	int16_t k;        /* S+4: the interval the integral is scaled with */
	int16_t left;     /* updates left at this gain index */
	uint16_t age;     /* updates since the state's class changed, at most 32000 */
	uint16_t div;     /* D */
	int8_t index;     /* the gain index */
	uint8_t state;    /* L1_AFC_TRACK_* or 0 before the first */
	uint8_t cls;      /* the state's class (0 the search, 1 a channel's, 2 the idle camp) */
	uint8_t set;      /* the gain set */
	uint8_t n;        /* the idle camp's paging period in multiframes */
	int16_t x;        /* the last update's measurement (Hz) */
	uint16_t samples; /* and its number of words */
	/* The drift predictor (A0BB38BC, fact 51): q (S+0x2C) and its step (S+0x39); the model's
	 * slope and the uplink's lowest power control level (A8F1D6C6, 0x20 none) it is scaled by. */
	int32_t q;
	uint8_t q_step;
	uint8_t pcl;
	int32_t slope;
};

/* Before a search: the correction back to f (the start value), the integral and the words dropped
 * (the stock's A0B213A0 and A0BB3F2E). */
void l1_afc_track_reset(struct l1_afc_track *t, int32_t f);
/* A state for the cell on band (enum gsm_l1_band); n the paging period (idle camp). class_change
 * makes it start over as after another class of state (the stock's dedicated and packet ones). */
void l1_afc_track_enter(struct l1_afc_track *t, uint8_t state, uint8_t band, uint8_t n,
        bool class_change);
/* A word from an SCH result's FCCH (as read) or from a received burst (clamped; quality the
 * burst's word 0x8F scaled as the stock does, l1_timing_quality()): always taken, or a traffic
 * channel's that may not have been sent, only when received well. */
void l1_afc_track_sync(struct l1_afc_track *t, int16_t word);
void l1_afc_track_burst(struct l1_afc_track *t, int16_t word, uint16_t quality);
void l1_afc_track_burst_if_good(struct l1_afc_track *t, int16_t word, uint16_t quality);
/* A packet channel's burst (gsm-l1-rf.md fact 55); kind is its word 0x87. */
void l1_afc_track_packet(struct l1_afc_track *t, int16_t word, uint16_t quality, uint16_t kind);
/* The mean of the words since the last update, 0 without any. */
int32_t l1_afc_track_mean(const struct l1_afc_track *t);
/* 0x0F's fast step: true when it moved f. */
bool l1_afc_track_fast(struct l1_afc_track *t);
/* The update: the mean of the words since the last one, the schedule's gains; returns the new
 * correction. k: the interval (frames) since the last update, k_prev the nominal one. */
int32_t l1_afc_track_update(struct l1_afc_track *t, int16_t k, int16_t k_prev);
/*
 * The stock's start value A8F1D658 (doc/hw/gsm-l1-rf.md fact 47): the model's correction at the
 * radio start, moved only by the learning. Before each search (A0B21342) the counter passes 40
 * and the value moves 1/16 toward the model, then every 5th search; after each camp update
 * (A0B2110A, with the correction before it): in 0x0D and 0x0E an update with exactly one block,
 * of high quality, adds the correction, 30 of them move the value a quarter toward their mean
 * (and clear the counter), any other update starts the 30 over; in 0x0F-0x11 three high-quality
 * blocks move it 1/16 toward the correction. Divisions truncate toward zero.
 */
struct l1_afc_start {
	int32_t f;
	int32_t sum;   /* A8F1D668 */
	uint8_t n;     /* A8F1D660 */
	uint8_t calls; /* A8F1D65D */
	uint32_t moves;
};
void l1_afc_start_init(struct l1_afc_start *s, int32_t model);
int32_t l1_afc_start_search(struct l1_afc_start *s, int32_t model);
void l1_afc_start_learn(struct l1_afc_start *s, uint8_t state, uint16_t count, uint16_t hq,
        int32_t f);

/*
 * The stock's AFC learning (doc/hw/gsm-l1-rf.md facts 32, 48, 49): the oscillator model's flags
 * and rings, the receive-gain module's level variability (A8F1E764) and failed mark (A8F1E760),
 * and EEFULL 5439's sums (data 0x34-0x47). A sample is taken at an update when every condition
 * of the mask holds; it changes the sums, which the stock then writes back (data 0x34, 16 bytes).
 */
#define L1_AFC_LEARN_AT    0x34u /* EEFULL 5439's sums, written back after each sample */
#define L1_AFC_LEARN_LEN   16u
#define L1_AFC_LEARN_KEPT  0x14u /* 0x34-0x47 in RAM: the written 16, the fit count, the dc */
#define L1_AFC_LEARN_MASK  0x7FDu

struct l1_afc_learn {
	int32_t f;          /* M+0x00: the model's correction at dc */
	int16_t dc;         /* M+0x04 */
	int16_t ref_dc;     /* M+0x0E */
	uint16_t flags;     /* M+0x6E: bits 0, 2 (the model), 9 (the idle camp), 10 (rings full) */
	int16_t c[4], c_n, c_i, c_sum;   /* M+0x26, +0x20, +0x24, +0x22 */
	int32_t fr[4];                   /* M+0x30 */
	int16_t fr_i;                    /* M+0x40 */
	int16_t d[16], d_n, d_i, d_sum;  /* M+0x48, +0x42, +0x46, +0x44 */
	int16_t holdoff;    /* M+0x68 */
	uint16_t steady;    /* M+0x6A */
	int16_t last_dc;    /* M+0x6C */
	uint16_t var;       /* A8F1E764 */
	uint16_t var_prev;  /* A8F1E766 */
	uint16_t failed;    /* A8F1E760 */
	uint16_t cond;      /* the last update's conditions, the mask's bits */
	uint32_t samples;   /* since the layer started */
	uint8_t rec[L1_AFC_LEARN_KEPT];
};

/* At the layer's start: the RAM copy of 5439's sums (data, size bytes of the block's data). */
void l1_afc_learn_init(struct l1_afc_learn *l, int16_t ref_dc, const uint8_t *data, uint32_t size);
/* Each evaluation of the model (A0BB2CCE): its correction f at the VCXO temperature dc. */
void l1_afc_learn_model(struct l1_afc_learn *l, int16_t dc, int32_t f);
/* Each state entry (FUN_a0bb2f10). */
void l1_afc_learn_enter(struct l1_afc_learn *l, uint8_t state);
/* The receive gain entering a mode (900), and the idle receive's serving level once a paging
 * period (FUN_a0b22dbe; only differences count, in eighths of a dB). */
void l1_afc_learn_agc_enter(struct l1_afc_learn *l);
void l1_afc_learn_level(struct l1_afc_learn *l, uint16_t v);
/* At an update, before it, with its measurement x (Hz) and the frames since the last (A0BB2FCA):
 * true when a sample changed the sums (the stock then writes rec[0..15] to 5439 +0x34). */
bool l1_afc_learn_update(struct l1_afc_learn *l, int32_t x, uint32_t frames);
/* The update's sample step without its hold-off and conditions: a test's sample
 * (gsm_l1_afc_learn). */
void l1_afc_learn_take(struct l1_afc_learn *l);
/* After an update, with its new correction (FUN_a0bb2db8). */
void l1_afc_learn_after(struct l1_afc_learn *l, int32_t f);

/*
 * The write of the sums (FUN_a0b218ce's path), with D132's checks: 5439 read back as stored
 * (version 1, 0x5C bytes, every byte but the 16 equal to loaded, the 16 equal to the last written
 * ones in prev), written through write, and read again: the 16 new bytes, the rest unchanged.
 * 0, or a negative errno with nothing written (-EINVAL a mismatch before the write, -ENOENT no
 * block) or after a write (-EIO the read back differs, else write's error).
 */
struct l1_afc_learn_io {
	int (*read)(uint32_t id, uint8_t *buf, uint32_t max, uint32_t *len, uint8_t *version);
	int (*write)(uint32_t id, uint32_t offset, const uint8_t *data, uint32_t len);
};
int l1_afc_learn_save(const struct l1_afc_learn_io *io, const uint8_t *loaded,
        const uint8_t *prev, const uint8_t *rec);

/* Word 0x90 of a burst: fresh (not yet taken) and with a usable level word (0x8A), as the stock
 * takes it; l1_afc_word_taken() the value the stock writes back to mark it. */
bool l1_afc_word_fresh(uint16_t freq, uint16_t level);
uint16_t l1_afc_word_taken(uint16_t freq);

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
