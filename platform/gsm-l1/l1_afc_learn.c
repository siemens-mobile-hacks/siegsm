/* SPDX-License-Identifier: MIT */
/*
 * The stock's AFC learning (l1_afc.h; doc/hw/gsm-l1-rf.md facts 32, 48, 49). Pure, for the host
 * tests; l1_afc.c feeds it and writes the sums through l1_afc_learn_save().
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "l1_afc.h"

#define F_DC_OK      0x001u /* 0xA7 <= dc <= 0x1A7 */
#define F_DC_MOVED   0x004u /* dc more than 7 from the last sample's */
#define F_STEADY     0x008u
#define F_D_OLDEST   0x010u
#define F_D_SUM      0x020u
#define F_X          0x040u
#define F_LEVEL      0x080u
#define F_NOT_FAILED 0x100u
#define F_IDLE       0x200u
#define F_FULL       0x400u

#define HOLDOFF_TRY     0x56
#define HOLDOFF_IDLE    0xB34
#define HOLDOFF_CHANNEL 0x2F9D
#define C_CLAMP         8000
#define D_CAP           0x780
#define VAR_MIN         200u
#define VAR_MAX         900u
#define VAR_STEADY      0x138u
#define FAILED_BELOW    0x308u
#define FITS_MAX        0x7FFEu

/* Offsets in rec (5439's data from 0x34). */
#define R_COUNT 0x01u
#define R_DT    0x02u
#define R_DEV   0x04u
#define R_DT2   0x08u
#define R_DTDEV 0x0Cu
#define R_FITS  0x10u
#define R_DC    0x12u

static uint16_t get16(const uint8_t *p) {
	return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t get32(const uint8_t *p) {
	return get16(p) | (uint32_t)get16(p + 2) << 16;
}

static void put16(uint8_t *p, uint16_t v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
	put16(p, (uint16_t)v);
	put16(p + 2, (uint16_t)(v >> 16));
}

static void full_flag(struct l1_afc_learn *l) {
	if (l->c_n == 4 && l->d_n == 16)
		l->flags |= F_FULL;
	else
		l->flags &= (uint16_t)~F_FULL;
}

void l1_afc_learn_init(struct l1_afc_learn *l, int16_t ref_dc, const uint8_t *data, uint32_t size) {
	memset(l, 0, sizeof(*l));
	l->ref_dc = ref_dc;
	if (data && size >= L1_AFC_LEARN_AT + L1_AFC_LEARN_KEPT)
		memcpy(l->rec, data + L1_AFC_LEARN_AT, L1_AFC_LEARN_KEPT);
	l->last_dc = (int16_t)get16(l->rec + R_DC);
	l->var = VAR_MAX;
}

void l1_afc_learn_model(struct l1_afc_learn *l, int16_t dc, int32_t f) {
	int32_t moved = (int32_t)dc - l->last_dc;
	uint16_t flags = l->flags & (uint16_t)~7u;

	l->dc = dc;
	l->f = f;
	if (moved < -7 || moved > 7)
		flags |= F_DC_MOVED;
	if ((uint32_t)((int32_t)dc - 0xA7) < 0x101u)
		flags |= F_DC_OK;
	l->flags = flags;
}

void l1_afc_learn_enter(struct l1_afc_learn *l, uint8_t state) {
	l->flags &= (uint16_t)~F_IDLE;
	switch (state) {
	case L1_AFC_TRACK_SEARCH:
		l->holdoff = HOLDOFF_IDLE;
		l->c_n = 0;
		l->c_sum = 0;
		l->d_n = 0;
		l->fr[0] = 0;
		l->d_sum = 0;
		return;
	case L1_AFC_TRACK_IDLE:
		l->flags |= F_IDLE;
		l->steady = 4;
		/* fall through */
	case L1_AFC_TRACK_ACCESS:
		if (l->holdoff < HOLDOFF_IDLE)
			l->holdoff = HOLDOFF_IDLE;
		return;
	case 0x0Fu:
	case L1_AFC_TRACK_DEDICATED:
	case 0x11u:
		if (l->holdoff < HOLDOFF_CHANNEL)
			l->holdoff = HOLDOFF_CHANNEL;
		return;
	default:
		l->holdoff = HOLDOFF_IDLE;
		return;
	}
}

void l1_afc_learn_agc_enter(struct l1_afc_learn *l) {
	l->var = VAR_MAX;
}

void l1_afc_learn_level(struct l1_afc_learn *l, uint16_t v) {
	uint32_t delta = v < l->var_prev ? (uint32_t)l->var_prev - v : (uint32_t)v - l->var_prev;
	uint32_t t = l->var;

	if (delta * 16u <= t) {
		t -= t >> 5;
		if (t < VAR_MIN)
			t = VAR_MIN;
	} else {
		t += t >> 2;
		if (t > VAR_MAX)
			t = VAR_MAX;
	}
	l->var = (uint16_t)t;
	l->var_prev = v;
}

static uint16_t conditions(const struct l1_afc_learn *l, int32_t x) {
	uint16_t c = l->flags;

	if (l->steady == 0)
		c |= F_STEADY;
	if ((uint32_t)((int32_t)l->d[l->d_i] + 7) <= 14u)
		c |= F_D_OLDEST;
	if (l->d_sum >= -0x65 && l->d_sum <= 0x65)
		c |= F_D_SUM;
	if (x >= -25 && x <= 25)
		c |= F_X;
	if (l->var <= VAR_STEADY)
		c |= F_LEVEL;
	if (l->failed < FAILED_BELOW)
		c |= F_NOT_FAILED;
	return c & L1_AFC_LEARN_MASK;
}

static int32_t trunc_div(int32_t a, int32_t b) {
	return a / b; /* C truncates toward zero, as the stock's shifts with the sign bias */
}

bool l1_afc_learn_update(struct l1_afc_learn *l, int32_t x, uint32_t frames) {
	l->cond = conditions(l, x);
	if (l->holdoff >= HOLDOFF_TRY) {
		if (frames >> 4 <= (uint32_t)l->holdoff)
			l->holdoff = (int16_t)(l->holdoff - (int16_t)(frames >> 4));
		return false;
	}
	if (l->cond != L1_AFC_LEARN_MASK)
		return false;
	l1_afc_learn_take(l);
	return true;
}

void l1_afc_learn_take(struct l1_afc_learn *l) {
	uint8_t *r = l->rec;
	uint16_t dt = (uint16_t)(l->dc - l->ref_dc);
	int32_t dev = trunc_div(l->c_sum, 4) * 16 - l->f;
	uint8_t count = (uint8_t)(r[R_COUNT] + 1u);

	l->flags &= (uint16_t)~F_DC_MOVED;
	l->last_dc = l->dc;
	r[R_COUNT] = count;
	put16(r + R_DT, (uint16_t)(get16(r + R_DT) + dt));
	put32(r + R_DEV, get32(r + R_DEV) + (uint32_t)dev);
	put32(r + R_DT2, get32(r + R_DT2) + (uint32_t)(int32_t)(int16_t)(uint16_t)((uint32_t)dt * dt));
	put32(r + R_DTDEV, get32(r + R_DTDEV) + (uint32_t)(int16_t)dt * (uint32_t)dev);
	put16(r + R_DC, (uint16_t)l->dc);
	if (count > 15) {
		/* The stock fits a line here and drops the result (fact 32). */
		memset(r + R_COUNT, 0, R_FITS - R_COUNT);
		if (get16(r + R_FITS) < FITS_MAX)
			put16(r + R_FITS, (uint16_t)(get16(r + R_FITS) + 1u));
	}
	l->samples++;
}

void l1_afc_learn_after(struct l1_afc_learn *l, int32_t f) {
	int32_t c = (f + 8) >> 4;

	c = c < -C_CLAMP ? -C_CLAMP : c > C_CLAMP ? C_CLAMP : c;
	if (l->c_n < 4) {
		l->c_i = l->c_n;
		l->c[l->c_i] = 0;
		l->c_n++;
		full_flag(l);
	}
	l->c_sum = (int16_t)(l->c_sum + (int16_t)c - l->c[l->c_i]);
	l->c[l->c_i] = (int16_t)c;
	l->c_i = (int16_t)((l->c_i + 1) & 3);

	int16_t d = (int16_t)((int16_t)l->fr[l->fr_i] - (int16_t)f);

	l->fr[l->fr_i] = f;
	l->fr_i = (int16_t)(l->fr_i < 3 ? l->fr_i + 1 : 0);
	if (d < 0)
		d = (int16_t)-d;
	if (d > D_CAP)
		d = D_CAP;
	if (l->d_n < 16) {
		l->d_i = l->d_n;
		l->d[l->d_i] = 0;
		l->d_n++;
		full_flag(l);
	}
	int16_t at = l->d_i;

	l->d_sum = (int16_t)(l->d_sum + d - l->d[at]);
	l->d[at] = d;
	l->d_i = (int16_t)((at + 1) & 15);
	if (at == 0 || at == 8)
		l->steady = l->d_sum < -0xFF || l->d_sum > 0xFF || !(l->flags & F_FULL)
		                    ? 4u
		                    : (uint16_t)(l->steady >> 1);
}

static bool same_but(const uint8_t *a, const uint8_t *b, const uint8_t *mid) {
	return memcmp(a, b, L1_AFC_LEARN_AT) == 0 &&
	       memcmp(a + L1_AFC_LEARN_AT, mid, L1_AFC_LEARN_LEN) == 0 &&
	       memcmp(a + L1_AFC_LEARN_AT + L1_AFC_LEARN_LEN, b + L1_AFC_LEARN_AT + L1_AFC_LEARN_LEN,
	               L1_AFC_MODEL_SIZE - L1_AFC_LEARN_AT - L1_AFC_LEARN_LEN) == 0;
}

static int read_model(const struct l1_afc_learn_io *io, uint8_t *buf) {
	uint32_t len = 0;
	uint8_t version = 0;

	if (io->read(L1_AFC_MODEL_ID, buf, L1_AFC_MODEL_SIZE, &len, &version) != 0)
		return -ENOENT;
	return version == 1 && len == L1_AFC_MODEL_SIZE ? 0 : -EINVAL;
}

int l1_afc_learn_save(const struct l1_afc_learn_io *io, const uint8_t *loaded,
        const uint8_t *prev, const uint8_t *rec) {
	uint8_t buf[L1_AFC_MODEL_SIZE];
	int err = read_model(io, buf);

	if (err)
		return err;
	if (!same_but(buf, loaded, prev))
		return -EINVAL;
	err = io->write(L1_AFC_MODEL_ID, L1_AFC_LEARN_AT, rec, L1_AFC_LEARN_LEN);
	if (err)
		return err;
	if (read_model(io, buf) != 0 || !same_but(buf, loaded, rec))
		return -EIO;
	return 0;
}
