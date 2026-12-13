/* SPDX-License-Identifier: MIT */
/*
 * platform/gsm-l1's AFC start value (l1_afc_cal.c, doc/hw/gsm-l1-rf.md facts 27-31): the block
 * checks and the stock's arithmetic on blocks built here, against a 64-bit reference; with
 * FW89_FULLFLASH_<BOARD> set (read only), the phone's own EEFULL 5439 and 5437 (eefull_read) and
 * EELITE 306 parse, and the start value over -30..+80 C stays on the curve and matches the
 * reference. No phone's values are kept here.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <board.h>

#include "../lib/check.h"
#include "eelite.h"
#include "l1_afc.h"

static uint8_t model[L1_AFC_MODEL_SIZE], state[L1_AFC_STATE_SIZE], curve[L1_AFC_CURVE_SIZE];

static void put16(uint8_t *p, int v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)((unsigned)v >> 8);
}

static void put32(uint8_t *p, int32_t v) {
	put16(p, (int)(v & 0xFFFF));
	put16(p + 2, (int)((uint32_t)v >> 16));
}

static void build(void) {
	static const int PNM[5] = {0, 8000, 16000, 24000, 32767}, F[5] = {-1200, -600, 0, 600, 1100};

	memset(model, 0, sizeof(model));
	put32(model + 0x0C, 26000000);
	put16(model + 0x10, 250);
	put32(model + 0x24, 5000);
	put32(model + 0x28, -700);
	put32(model + 0x2C, -1500);
	put32(model + 0x30, 300);
	memset(state, 0, sizeof(state));
	state[0] = 1;
	put16(state + 0x3C, 0x4321);
	memset(curve, 0, sizeof(curve));
	put16(curve, 1);
	put16(curve + 0x12, 5);
	for (int i = 0; i < 5; i++) {
		put16(curve + 0x14 + 4 * i, PNM[i]);
		put16(curve + 0x16 + 4 * i, F[i]);
	}
}

static enum l1_afc_status parse(struct l1_afc_cal *cal) {
	struct l1_afc_src m = {model, sizeof(model), 1, true}, s = {state, sizeof(state), 1, true},
	                  c = {curve, sizeof(curve), 1, true};

	return l1_afc_parse(&m, &s, &c, cal);
}

/* The stock's evaluation written out in 64 bits (no wrap in the range tested). */
static int64_t tdiv(int64_t a, int64_t b) {
	return a / b; /* C truncates toward zero, as the stock's divisions */
}

static int64_t fdiv(int64_t a, int64_t b) {
	int64_t q = a / b;

	return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

static int32_t ref_model(const struct l1_afc_cal *cal, int dc) {
	int64_t t = tdiv(dc, 10);
	int64_t a = (int64_t)cal->c[3] * t * t * t;
	int64_t b = (int64_t)cal->c[2] * t * t + tdiv(a, 16);
	int64_t c = (int64_t)cal->c[1] * t + tdiv(b, 16);

	return (int32_t)-fdiv((cal->c[0] + tdiv(c, 8)) * cal->scale, 128);
}

static int ref_value(const struct l1_afc_cal *cal, int32_t f) {
	unsigned int last = cal->n - 1;

	if (f < cal->f64[0] * 64)
		return cal->pnm[0];
	if (f >= cal->f64[last] * 64)
		return cal->pnm[last];
	for (unsigned int i = 0; i < last; i++)
		if (f >= cal->f64[i] * 64 && f < cal->f64[i + 1] * 64)
			return (int)tdiv((int64_t)(f - cal->f64[i] * 64) * (cal->pnm[i + 1] - cal->pnm[i]) +
			                         (int64_t)(cal->f64[i + 1] - cal->f64[i]) * 64 * cal->pnm[i],
			        (int64_t)(cal->f64[i + 1] - cal->f64[i]) * 64);
	return -1;
}

static void test_synthetic(void) {
	struct l1_afc_cal cal;

	build();
	CHECK_INT(parse(&cal), L1_AFC_OK);
	CHECK_INT(cal.scale, 104);
	CHECK_INT(cal.ref_dc, 250);
	CHECK_INT(cal.n, 5);
	CHECK_INT(cal.mode, 0);
	for (int dc = -400; dc <= 900; dc++) {
		int32_t f = l1_afc_model(&cal, (int16_t)dc);

		CHECK_INT(f, ref_model(&cal, dc));
		CHECK_INT(l1_afc_value(&cal, f), ref_value(&cal, f));
	}
	/* -0.9 C counts as 0 C (the division truncates), -1.0 C doesn't */
	CHECK_INT(l1_afc_model(&cal, -9), l1_afc_model(&cal, 0));
	CHECK(l1_afc_model(&cal, -10) != l1_afc_model(&cal, 0));
	/* the curve's ends clamp; a point maps to its own value */
	CHECK_INT(l1_afc_value(&cal, -1200 * 64 - 1), 0);
	CHECK_INT(l1_afc_value(&cal, 1100 * 64), 32767);
	CHECK_INT(l1_afc_value(&cal, 600 * 64), 24000);
	CHECK_INT(l1_afc_value(&cal, -300 * 64), 12000);

	/* 5437: the fixed value in modes 2 and 3, the curve in 0 and 1; an inner version the
	 * stock resets is mode 0 */
	state[0x1A] = 2;
	CHECK_INT(parse(&cal), L1_AFC_OK);
	CHECK_INT(l1_afc_value(&cal, 0), 0x4321);
	state[0x1A] = 1;
	parse(&cal);
	CHECK_INT(l1_afc_value(&cal, 0), 16000);
	state[0x1A] = 3;
	state[0] = 2;
	parse(&cal);
	CHECK_INT(cal.mode, 0);

	struct l1_afc_src none = {0}, m = {model, sizeof(model), 1, true},
	                  c = {curve, sizeof(curve), 1, true};
	CHECK_INT(l1_afc_parse(&m, &none, &c, &cal), L1_AFC_OK);
	CHECK_INT(l1_afc_parse(&none, &none, &c, &cal), L1_AFC_NO_MODEL);
	CHECK_INT(l1_afc_parse(&m, &none, &none, &cal), L1_AFC_NO_CURVE);
	m.version = 2;
	CHECK_INT(l1_afc_parse(&m, &none, &c, &cal), L1_AFC_BAD_MODEL);
	m = (struct l1_afc_src){model, sizeof(model) - 1, 1, true};
	CHECK_INT(l1_afc_parse(&m, &none, &c, &cal), L1_AFC_BAD_MODEL);
	m.size = sizeof(model);
	put32(model + 0x0C, 0);
	CHECK_INT(l1_afc_parse(&m, &none, &c, &cal), L1_AFC_BAD_MODEL);
	build();
	struct l1_afc_src s = {state, sizeof(state) - 1, 1, true};
	CHECK_INT(l1_afc_parse(&m, &s, &c, &cal), L1_AFC_BAD_STATE);
	c.version = 0;
	CHECK_INT(l1_afc_parse(&m, &none, &c, &cal), L1_AFC_BAD_CURVE);
	c.version = 1;
	put16(curve + 0x12, 2); /* the stock wants at least three points */
	CHECK_INT(l1_afc_parse(&m, &none, &c, &cal), L1_AFC_BAD_CURVE);
	put16(curve + 0x12, 51);
	CHECK_INT(l1_afc_parse(&m, &none, &c, &cal), L1_AFC_BAD_CURVE);
	build();
	put16(curve + 0x16 + 8, -600); /* point 2's frequency equals point 1's */
	CHECK_INT(l1_afc_parse(&m, &none, &c, &cal), L1_AFC_BAD_CURVE);
	build();
	put16(curve + 0x14 + 8, 7000); /* point 2's value below point 1's */
	CHECK_INT(l1_afc_parse(&m, &none, &c, &cal), L1_AFC_BAD_CURVE);
	build();
	put16(curve + 0x16, 2000); /* the first frequency above the last */
	CHECK_INT(l1_afc_parse(&m, &none, &c, &cal), L1_AFC_FALLING);
}

static uint8_t *read_region(const char *path, const char *name, uint32_t *size) {
	for (size_t i = 0; i < fw89_board()->region_count; i++) {
		const struct fw89_board_region *r = &fw89_board()->regions[i];

		if (strcmp(r->name, name) != 0)
			continue;
		uint8_t *p = malloc(r->size);
		FILE *f = fopen(path, "rb");

		CHECK(p && f);
		if (!p || !f) {
			free(p);
			if (f)
				fclose(f);
			return NULL;
		}
		fseek(f, (long)(r->start - 0xA0000000u), SEEK_SET);
		CHECK_INT(fread(p, 1, r->size, f), r->size);
		fclose(f);
		*size = r->size;
		return p;
	}
	CHECK(0);
	return NULL;
}

static void test_fullflash(void) {
	const char *path = getenv(FULLFLASH_VAR);

	if (!path || !*path) {
		printf("test_l1_afc: %s not set, the phone's own blocks skipped\n", FULLFLASH_VAR);
		return;
	}
	uint32_t full_size = 0, lite_size = 0, len;
	uint8_t *full = read_region(path, "EEFULL", &full_size);
	uint8_t *lite = read_region(path, "EELITE", &lite_size);
	static uint8_t m[L1_AFC_MODEL_SIZE], s[L1_AFC_STATE_SIZE], small[8];
	uint8_t version;

	if (!full || !lite)
		goto out;
	struct l1_afc_src ms = {0}, ss = {0}, cs = {0};
	CHECK_INT(eefull_read(full, full_size, L1_AFC_MODEL_ID, m, sizeof(m), &len, &version), 0);
	ms = (struct l1_afc_src){m, len, version, true};
	CHECK_INT(len, L1_AFC_MODEL_SIZE);
	CHECK_INT(m[0x0C] | m[0x0D] << 8 | m[0x0E] << 16 | (uint32_t)m[0x0F] << 24, 26000000);
	CHECK_INT(eefull_read(full, full_size, L1_AFC_STATE_ID, s, sizeof(s), &len, &version), 0);
	ss = (struct l1_afc_src){s, len, version, true};
	CHECK_INT(eefull_read(full, full_size, L1_AFC_STATE_ID, small, sizeof(small), &len, &version),
	        -ENOSPC);
	CHECK_INT(eefull_read(full, full_size, 4999, s, sizeof(s), &len, &version), -ENOENT);

	struct eelite_block e;
	CHECK_INT(eelite_find(lite, lite_size, L1_AFC_CURVE_ID, &e), 0);
	cs = (struct l1_afc_src){e.data, e.size, e.version, true};

	struct l1_afc_cal cal;
	CHECK_INT(l1_afc_parse(&ms, &ss, &cs, &cal), L1_AFC_OK);
	CHECK_INT(cal.mode, 0);
	for (int dc = -300; dc <= 800; dc++) {
		int32_t f = l1_afc_model(&cal, (int16_t)dc);
		int v = l1_afc_value(&cal, f);

		CHECK_INT(f, ref_model(&cal, dc));
		CHECK_INT(v, ref_value(&cal, f));
		CHECK(v >= cal.pnm[0] && v <= cal.pnm[cal.n - 1]);
	}
	/* at room temperature the value lies inside the curve, not at an end */
	int v = l1_afc_value(&cal, l1_afc_model(&cal, 220));
	CHECK(v > cal.pnm[0] && v < cal.pnm[cal.n - 1]);
out:
	free(full);
	free(lite);
}

int main(void) {
	test_synthetic();
	test_fullflash();
	return check_result("test_l1_afc");
}
