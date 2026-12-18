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
static volatile uint8_t status = L1_AFC_NOT_READ;
static volatile int16_t temp_dc;
static volatile int32_t correction;

static void read_full(uint32_t id, uint8_t *buf, uint32_t max, struct l1_afc_src *src) {
	uint32_t len;
	uint8_t version;

	*src = (struct l1_afc_src){0};
	if (l1hw_cal_eefull(id, buf, max, &len, &version) == 0)
		*src = (struct l1_afc_src){buf, len, version, true};
}

static void load(void) {
	struct l1_afc_src model, state, curve = {0};
	struct l1hw_cal_block e;

	read_full(L1_AFC_MODEL_ID, model_buf, sizeof(model_buf), &model);
	read_full(L1_AFC_STATE_ID, state_buf, sizeof(state_buf), &state);
	int ret = l1hw_cal_eelite(L1_AFC_CURVE_ID, &e);

	/* The curve is 0xDC bytes, never one the index holds inline (a copy that would go away). */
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
		value = l1_afc_value(&cal, correction);
		status = L1_AFC_OK;
	}
	start = value;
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
