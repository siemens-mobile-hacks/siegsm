/* SPDX-License-Identifier: MIT */
/*
 * The AFC model's blocks and its evaluation (l1_afc.h; doc/hw/gsm-l1-rf.md facts 27-31). The
 * arithmetic is the stock's 32-bit one: products wrap, the divisions by 10, 16, 8 and between the
 * curve's points truncate toward zero, the shift by 7 rounds down.
 */
#include <stdint.h>
#include <string.h>

#include "l1_afc.h"

#define MODEL_REF     0x0Cu
#define MODEL_REF_DC  0x10u
#define MODEL_C0      0x24u
#define STATE_VERSION 0x00u
#define STATE_MODE    0x1Au
#define STATE_FIXED   0x3Cu
#define CURVE_COUNT   0x12u
#define CURVE_POINTS  0x14u

static uint16_t u16(const uint8_t *p) {
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t u32(const uint8_t *p) {
	return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static enum l1_afc_status parse_curve(const struct l1_afc_src *b, struct l1_afc_cal *cal) {
	if (!b->found)
		return L1_AFC_NO_CURVE;
	if (b->version != 1 || b->size != L1_AFC_CURVE_SIZE)
		return L1_AFC_BAD_CURVE;
	unsigned int last = (uint16_t)(u16(b->data + CURVE_COUNT) - 1u);

	if (last < 2u || last >= L1_AFC_POINTS_MAX)
		return L1_AFC_BAD_CURVE;
	cal->n = last + 1u;
	for (unsigned int i = 0; i < cal->n; i++) {
		cal->pnm[i] = u16(b->data + CURVE_POINTS + 4u * i);
		cal->f64[i] = (int16_t)u16(b->data + CURVE_POINTS + 4u * i + 2u);
	}
	if (cal->f64[0] > cal->f64[last])
		return L1_AFC_FALLING;
	for (unsigned int i = 0; i < last; i++)
		if (cal->f64[i + 1] <= cal->f64[i] || cal->pnm[i + 1] <= cal->pnm[i])
			return L1_AFC_BAD_CURVE;
	return L1_AFC_OK;
}

enum l1_afc_status l1_afc_parse(const struct l1_afc_src *model, const struct l1_afc_src *state,
        const struct l1_afc_src *curve, struct l1_afc_cal *cal) {
	memset(cal, 0, sizeof(*cal));
	if (!model->found)
		return L1_AFC_NO_MODEL;
	if (model->version != 1 || model->size != L1_AFC_MODEL_SIZE)
		return L1_AFC_BAD_MODEL;
	uint32_t scale = (u32(model->data + MODEL_REF) << 2) / 1000000u;

	if (scale == 0 || scale > INT16_MAX)
		return L1_AFC_BAD_MODEL;
	cal->scale = (int16_t)scale;
	cal->ref_dc = (int16_t)u16(model->data + MODEL_REF_DC);
	for (unsigned int i = 0; i < 4; i++)
		cal->c[i] = (int32_t)u32(model->data + MODEL_C0 + 4u * i);
	/* Without the block, or with an inner version the stock would reset, the curve. */
	if (state->found) {
		if (state->version != 1 || state->size != L1_AFC_STATE_SIZE)
			return L1_AFC_BAD_STATE;
		if (state->data[STATE_VERSION] == 1) {
			cal->mode = state->data[STATE_MODE] & 3u;
			cal->fixed = u16(state->data + STATE_FIXED);
		}
	}
	return parse_curve(curve, cal);
}

static int32_t floor_shift(int32_t v, unsigned int n) {
	return v >= 0 ? v >> n : ~(~v >> n);
}

int32_t l1_afc_model(const struct l1_afc_cal *cal, int16_t dc) {
	uint32_t t = (uint32_t)(int32_t)(dc / 10);
	int32_t a = (int32_t)((uint32_t)cal->c[3] * t * t * t);
	int32_t b = (int32_t)((uint32_t)cal->c[2] * t * t + (uint32_t)(a / 16));
	int32_t c = (int32_t)((uint32_t)cal->c[1] * t + (uint32_t)(b / 16));
	int32_t s = (int32_t)((uint32_t)cal->c[0] + (uint32_t)(c / 8));
	int32_t p = (int32_t)((uint32_t)s * (uint32_t)(int32_t)cal->scale);

	return (int32_t)(0u - (uint32_t)floor_shift(p, 7));
}

uint16_t l1_afc_value(const struct l1_afc_cal *cal, int32_t f) {
	if (cal->mode >= 2u)
		return cal->fixed & 0x7FFFu;
	unsigned int last = cal->n - 1u, lo = 0;

	if (f < (int32_t)cal->f64[0] * 64)
		return cal->pnm[0] & 0x7FFFu;
	if (f >= (int32_t)cal->f64[last] * 64)
		return cal->pnm[last] & 0x7FFFu;
	while (lo + 1u < last && (int32_t)cal->f64[lo + 1u] * 64 <= f)
		lo++;
	int32_t f_lo = (int32_t)cal->f64[lo] * 64;
	int32_t div = ((int32_t)cal->f64[lo + 1u] - cal->f64[lo]) * 64;
	uint32_t num = (uint32_t)(f - f_lo) * (uint32_t)(cal->pnm[lo + 1u] - cal->pnm[lo]) +
	               (uint32_t)div * cal->pnm[lo];

	return (uint16_t)((int32_t)num / div) & 0x7FFFu;
}
