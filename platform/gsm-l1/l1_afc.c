/* SPDX-License-Identifier: MIT */
/*
 * The AFC start value (l1_afc.h): the phone's blocks read once, the value worked out from a fresh
 * VCXO temperature at the layer's start and for every cell search (thread), written by the frame
 * interrupt when the search starts. The stock reads the same sensor for the board and the VCXO
 * (gsm-l1-rf.md fact 30), so the reading is l1hw_temperature_dk()'s.
 */
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_afc.h"
#include "l1_internal.h"

static struct l1_afc_cal cal;
static enum l1_afc_status cal_status = L1_AFC_NOT_READ;
static bool loaded;
static uint8_t model_buf[L1_AFC_MODEL_SIZE], state_buf[L1_AFC_STATE_SIZE];

static volatile uint16_t start = L1_AFC_DEFAULT;
static volatile uint16_t curve_value = L1_AFC_DEFAULT; /* the curve's, also in the fixed modes */
static volatile uint8_t status = L1_AFC_NOT_READ;
static volatile int16_t temp_dc;
static volatile bool have_temp;
static volatile int32_t correction;
static volatile int32_t trial; /* gsm_l1_afc_trial(): added to the correction, for a hardware test */
static volatile int32_t base_f;  /* the correction the start value came from, the sub-range's included */
static volatile int32_t search_f; /* l1_afc_search_correct()'s sum since l1_afc_update() */

/* The Bright 6PLA's sub-range (l1_afc.h): read at the first radio start that has the chip, then
 * kept across radio starts; a move is saved into EEFULL 5436 +0x12 as the stock saves it (from
 * gsm_l1_work(), a thread), so the phone's next start takes it too. */
static struct l1_subrange_cal sub_cal;
static uint8_t sub_status = L1_SUBRANGE_OFF;
static bool sub_loaded;
static uint8_t sub_buf[L1_SUBRANGE_RANGE_SIZE];
static volatile uint16_t sub_applied; /* R7's since this radio start */
static volatile uint16_t sub_next;    /* for the next radio start */
static volatile uint32_t sub_moves;
static struct l1_subrange_track track;
static uint16_t sub_saved;  /* 5436 +0x12 as last read or written */
static uint16_t sub_failed; /* the value whose write failed: not tried again */
static bool sub_has_failed;
static uint32_t sub_saves;
static int32_t sub_save_err;

static void read_full(uint32_t id, uint8_t *buf, uint32_t max, struct l1_afc_src *src) {
	uint32_t len;
	uint8_t version;

	*src = (struct l1_afc_src){0};
	if (l1hw_cal_eefull(id, buf, max, &len, &version) == 0)
		*src = (struct l1_afc_src){buf, len, version, true};
}

static struct l1_afc_src curve;

static void load(void) {
	struct l1_afc_src model, state;
	struct l1hw_cal_block e;

	read_full(L1_AFC_MODEL_ID, model_buf, sizeof(model_buf), &model);
	read_full(L1_AFC_STATE_ID, state_buf, sizeof(state_buf), &state);
	int ret = l1hw_cal_eelite(L1_AFC_CURVE_ID, &e);

	/* The curve is 0xDC bytes, never one the index holds inline (a copy that would go away). */
	curve = (struct l1_afc_src){0};
	if (ret == 0 && e.data != e.inline_data)
		curve = (struct l1_afc_src){e.data, e.size, e.version, true};
	cal_status = l1_afc_parse(&model, &state, &curve, &cal);
	loaded = true;
}

void l1_afc_update(void) {
	int dk = 0;
	uint16_t value = L1_AFC_DEFAULT;

	if (!loaded)
		load();
	int err = l1hw_temperature_dk(&dk);
	if (err == 0)
		temp_dc = (int16_t)(dk - 2730);
	if (cal_status != L1_AFC_OK) {
		status = cal_status;
	} else if (err < 0) {
		status = L1_AFC_NO_TEMP;
	} else {
		correction = l1_afc_model(&cal, temp_dc);
		int32_t f = correction + trial;

		if (sub_status == L1_SUBRANGE_OK)
			f += l1_subrange_offset(&sub_cal, sub_applied);
		base_f = f;
		value = l1_afc_value(&cal, f);
		curve_value = l1_afc_curve(&cal, f);
		status = L1_AFC_OK;
	}
	if (err == 0)
		have_temp = true;
	search_f = 0;
	start = value;
}

/*
 * Frame interrupt: a found FCCH's frequency word moves the correction by as much, for the rest of
 * this search (doc/hw/gsm-l1-rf-bright6pla.md fact 31). The AFCVAL to write, with the output
 * enable; 0 when the AFC isn't the model's (0x4800 stays) or the move would leave the window.
 */
uint16_t l1_afc_search_correct(int16_t freq) {
	if (status != L1_AFC_OK)
		return 0;
	int32_t next = search_f + freq;

	if (next > L1_AFC_SEARCH_MAX || next < -L1_AFC_SEARCH_MAX)
		return 0;
	search_f = next;
	return (uint16_t)(l1_afc_value(&cal, base_f + next) | 0x8000u);
}

int32_t l1_afc_search_get(void) {
	return search_f;
}

static void sub_load(void) {
	struct l1hw_cal_block e;
	struct l1_afc_src step = {0}, range;

	if (l1hw_cal_eelite(L1_SUBRANGE_STEP_ID, &e) == 0)
		step = (struct l1_afc_src){e.data, e.size, e.version, true};
	read_full(L1_SUBRANGE_RANGE_ID, sub_buf, sizeof(sub_buf), &range);
	sub_status = l1_subrange_parse(&step, &range, &curve, &sub_cal);
	if (sub_status == L1_SUBRANGE_OK)
		sub_next = sub_saved = sub_cal.start;
	sub_loaded = true;
}

void l1_subrange_start(void) {
	if (l1hw_rf_chip() != L1HW_RF_BRIGHT6PLA) {
		sub_status = L1_SUBRANGE_OFF;
		sub_loaded = false;
	} else {
		if (!loaded)
			load();
		if (!sub_loaded)
			sub_load();
	}
	l1_subrange_reset(&track);
	if (sub_status != L1_SUBRANGE_OK)
		return;
	sub_applied = sub_next;
	l1hw_rf_subrange_set((uint8_t)sub_applied);
}

void l1_subrange_camp(bool camped) {
	if (sub_status == L1_SUBRANGE_OK && status == L1_AFC_OK)
		l1_subrange_track_camp(&track, camped, curve_value);
}

void l1_subrange_measured(void) {
	if (sub_status != L1_SUBRANGE_OK || status != L1_AFC_OK)
		return;
	uint16_t next = l1_subrange_update(&track, &sub_cal, sub_next, curve_value, have_temp, temp_dc);

	if (next != sub_next) {
		sub_next = next;
		sub_moves++;
	}
}

/* Thread (gsm_l1_work()): a move the watch made, written into EEFULL 5436 +0x12, little endian,
 * as the stock's A0B153DE writes it. A failed value isn't tried again until the next move. */
void l1_subrange_save(void) {
	uint16_t next = sub_next;

	if (sub_status != L1_SUBRANGE_OK || next == sub_saved || (sub_has_failed && next == sub_failed))
		return;
	uint8_t le[2] = {(uint8_t)next, (uint8_t)(next >> 8)};
	int err = l1hw_cal_eefull_write(L1_SUBRANGE_RANGE_ID, L1_SUBRANGE_START_AT, le, sizeof(le));

	sub_save_err = err;
	if (err == 0) {
		sub_saved = next;
		sub_saves++;
		sub_has_failed = false;
	} else {
		sub_failed = next;
		sub_has_failed = true;
	}
}

int l1_subrange_step(int dir) {
	if (sub_status != L1_SUBRANGE_OK)
		return -ENODEV;
	uint16_t next = sub_next;

	if (dir > 0 ? next >= sub_cal.high : next <= sub_cal.low)
		return -ERANGE;
	sub_next = (uint16_t)(dir > 0 ? next + 1 : next - 1);
	sub_moves++;
	return 0;
}

void l1_subrange_info(struct gsm_l1_subrange_info *out) {
	*out = (struct gsm_l1_subrange_info){
	        .status = sub_status,
	        .applied = sub_applied,
	        .next = sub_next,
	        .low = sub_cal.low,
	        .high = sub_cal.high,
	        .calibrated = sub_cal.calibrated,
	        .offset = sub_status == L1_SUBRANGE_OK ? l1_subrange_offset(&sub_cal, sub_applied) : 0,
	        .mean = (uint16_t)(track.mean / 1024),
	        .age = track.age,
	        .window_low = sub_cal.window_low,
	        .window_high = sub_cal.window_high,
	        .camped = track.camped,
	        .moves = sub_moves,
	        .saved = sub_saved,
	        .saves = sub_saves,
	        .save_err = sub_save_err,
	};
}

void l1_afc_trial(int32_t offset) {
	trial = offset;
}

int32_t l1_afc_trial_get(void) {
	return trial;
}

uint16_t l1_afc_start(void) {
	return start;
}

void l1_afc_info(int16_t *dc, int32_t *f, uint8_t *st, uint8_t *mode) {
	*dc = temp_dc;
	*f = correction;
	*st = status;
	*mode = cal.mode;
}
