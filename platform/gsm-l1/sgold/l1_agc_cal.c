/* SPDX-License-Identifier: MIT */
/*
 * The SGOLD's receive calibration and its two gain rules (doc/hw/gsm-l1-sgold.md, "Receive gain":
 * the stock's loader A13439B4, type 1 A135BB8C, type 2 A135C46C in S65v58).
 */
#include <errno.h>
#include <string.h>

#include "l1_agc.h"

const uint16_t l1_agc_block_id[L1_AGC_BLOCKS] = {55, 56, 57, 58, 144, 285};

#define LEVEL_REF  225
#define STEPS_1    41
#define STEPS_2    14
#define BIT_RANGE  0x80u
#define BIT_STAGE  0x40u /* type 2: another 6 dB */
#define STAGE_X8   48
#define BLOCK55    24u
#define FLAG_OFFSETS 1u /* block 285: the thresholds already hold range 1's offset */
#define FLAG_WANTED  2u

static uint16_t u16(const uint8_t *p) {
	return (uint16_t)(p[0] | p[1] << 8);
}

static int16_t s16(const uint8_t *p) {
	return (int16_t)u16(p);
}

/* The part of the transceiver in a block of n: the PMB6270's is the second. */
static unsigned int part(unsigned int n) {
	return n > 1u && l1hw_rf_chip() == L1HW_RF_PMB6270 ? 1u : 0u;
}

/* The stock's channel numbers: GSM 900 as P-, E- and R-GSM, then the other bands. */
static const struct {
	uint8_t band;
	uint16_t first, last;
	int16_t position; /* the first's calibration position; negative: channels layer 1 doesn't have */
} NUMBERS[] = {
	{L1HW_RF_GSM900, 0x065, 0x0E0, 50},
	{L1HW_RF_GSM900, 0x12D, 0x1DA, 0},
	{L1HW_RF_GSM900, 0x1F5, 0x2B6, -20},
	{L1HW_RF_DCS1800, 0x2BD, 0x432, 0},
	{L1HW_RF_PCS1900, 0x44D, 0x577, 0},
	{L1HW_RF_GSM850, 0x579, 0x5F4, 0},
};

/* One range's entries; false when a band every phone has is missing. */
static bool channels(int8_t corr[L1HW_RF_CHANNELS], const uint8_t *number, const uint8_t *value,
        const uint8_t *slope, unsigned int n) {
	unsigned int bands = 0, e = 0;

	while (e < n) {
		unsigned int b = 0, v = u16(number + 2 * e);

		while (b < sizeof(NUMBERS) / sizeof(NUMBERS[0]) && (v < NUMBERS[b].first || v > NUMBERS[b].last))
			b++;
		if (b == sizeof(NUMBERS) / sizeof(NUMBERS[0])) {
			e++;
			continue;
		}
		unsigned int next = NUMBERS[b].first;
		int32_t sum = 0, step = 0;

		for (unsigned int c = NUMBERS[b].first; c <= NUMBERS[b].last; c++) {
			if (c == next && e < n) {
				sum = s16(value + 2 * e) * 256;
				step = s16(slope + 2 * e);
				next = u16(number + 2 * e);
				if (next && (next < c || next > NUMBERS[b].last))
					return false;
				e++;
			} else {
				sum += step;
			}
			int position = NUMBERS[b].position + (int)(c - NUMBERS[b].first);
			unsigned int i = position < 0 ? L1HW_RF_CHANNELS
			                              : l1_agc_position_index(NUMBERS[b].band, (unsigned int)position);

			if (i < L1HW_RF_CHANNELS)
				corr[i] = (int8_t)(sum >> 10);
		}
		bands |= 1u << NUMBERS[b].band;
		if (e < n && !u16(number + 2 * e))
			break;
	}
	/* A phone has GSM 900 or 850, and DCS 1800. */
	return (bands & (1u << L1HW_RF_GSM900 | 1u << L1HW_RF_GSM850)) && (bands & 1u << L1HW_RF_DCS1800);
}

static bool parse_channels(struct l1_agc_cal *cal, const struct l1_agc_src src[L1_AGC_BLOCKS]) {
	const struct l1_agc_src *b = &src[L1_AGC_B56];
	unsigned int parts = b->version == 12u ? 1u : b->version - 12u;
	unsigned int range = b->size / parts / 2u; /* bytes */
	unsigned int at = part(parts) * 2u * range;

	/* The first half is range 1's. */
	for (unsigned int half = 0; half < 2u; half++, at += range)
		if (!channels(cal->corr[1u - half], b->data + at, src[L1_AGC_B57].data + at,
		            src[L1_AGC_B144].data + at, range / 2u))
			return false;
	return true;
}

static bool parse285(struct l1_agc_cal *cal, const uint8_t *d, uint32_t size) {
	unsigned int parts = u16(d), bands = u16(d + 2), p = part(parts);

	if (parts < 1u || parts > 3u || bands != L1HW_RF_BANDS || size < 2u * (3u + parts))
		return false;
	unsigned int at = u16(d + 4 + 2 * p), end = u16(d + 6 + 2 * p);

	if (at < 3u + parts || end > size / 2u || end < at + 10u)
		return false;
	d += 2u * at;
	cal->type = (uint8_t)u16(d);
	unsigned int flags = u16(d + 2);

	if (cal->type != (l1hw_rf_chip() == L1HW_RF_PMB6270 ? L1_AGC_RANGED : L1_AGC_STEPPED) ||
	    (cal->type == L1_AGC_RANGED && end - at < 26u))
		return false;
	d += 4;
	for (unsigned int b = 0; b < bands; b++) {
		const uint8_t *t = d + 2 * b;

		cal->threshold[0][1][b] = s16(t);
		cal->threshold[0][0][b] = s16(t + 2 * bands);
		if (cal->type == L1_AGC_STEPPED) {
			for (unsigned int r = 0; r < 2u && !(flags & FLAG_OFFSETS); r++)
				cal->threshold[0][r][b] = (int16_t)(cal->threshold[0][r][b] - cal->range_offset[1][b]);
			continue;
		}
		cal->threshold[1][1][b] = s16(t + 4 * bands);
		cal->threshold[1][0][b] = s16(t + 6 * bands);
		for (unsigned int k = 0; k < 4u && (flags & FLAG_OFFSETS); k++)
			cal->threshold[k / 2][k % 2][b] =
			        (int16_t)(cal->threshold[k / 2][k % 2][b] + cal->range_offset[1][b]);
		if (flags & FLAG_WANTED) {
			cal->wanted[1][b] = (int16_t)(cal->range_offset[1][b] - s16(t + 8 * bands));
			cal->wanted[0][b] = (int16_t)(cal->range_offset[0][b] - s16(t + 10 * bands));
		}
	}
	return true;
}

static bool size_ok(unsigned int i, const struct l1_agc_src *src) {
	const struct l1_agc_src *s = &src[i];
	unsigned int parts;

	switch (i) {
		case L1_AGC_B55:
			return s->version == 12u && s->size == BLOCK55;
		case L1_AGC_B56:
			parts = s->version >= 12u && s->version <= 15u ? s->version == 12u ? 1u : s->version - 12u : 0;
			return parts && s->size >= 4u * parts && s->size % (4u * parts) == 0;
		case L1_AGC_B57:
		case L1_AGC_B144:
			return s->size == src[L1_AGC_B56].size;
		case L1_AGC_B58:
			return s->size >= L1_AGC_ROW * L1_AGC_ROWS && s->size % (L1_AGC_ROW * L1_AGC_ROWS) == 0;
		default:
			return s->size >= 28u;
	}
}

/* What a chip does without its calibration: the steps as they are named, no offsets. */
static void nominal(struct l1_agc_cal *cal) {
	memset(cal, 0, sizeof(*cal));
	cal->monitor_ref = LEVEL_REF;
	cal->type = l1hw_rf_chip() == L1HW_RF_PMB6270 ? L1_AGC_RANGED : L1_AGC_STEPPED;
	cal->whole_mean = l1hw_rf_chip() == L1HW_RF_HD155165;
	/* The stock's own values before it reads the block (A135C920). */
	for (unsigned int b = 0; b < L1HW_RF_BANDS && cal->type == L1_AGC_RANGED; b++) {
		cal->threshold[0][1][b] = 0x1A0;
		cal->threshold[0][0][b] = 0x1B8;
		cal->threshold[1][1][b] = 0x2E0;
		cal->threshold[1][0][b] = 0x2F8;
	}
}

#define DEFAULT_ROW 3u /* 25 degrees C, until the sensor was read */

int l1_agc_parse(const struct l1_agc_src src[L1_AGC_BLOCKS], struct l1_agc_cal *cal) {
	int err = 0;
	unsigned int i;

	nominal(cal);
	for (i = 0; i < L1_AGC_BLOCKS && !err; i++) {
		if (!src[i].found || !src[i].data)
			err = -ENOENT;
		else if (!size_ok(i, src))
			err = -EINVAL;
	}
	if (!err) {
		const uint8_t *d = src[L1_AGC_B55].data;

		for (unsigned int b = 0; b < L1HW_RF_BANDS; b++) {
			cal->range_offset[1][b] = s16(d + 2 * b);
			cal->range_offset[0][b] = s16(d + 8 + 2 * b);
			cal->band_offset[b] = s16(d + 16 + 2 * b);
		}
		i = L1_AGC_B56 + 1u;
		err = parse_channels(cal, src) ? 0 : -EINVAL;
	}
	if (!err) {
		unsigned int parts = src[L1_AGC_B58].size / (L1_AGC_ROW * L1_AGC_ROWS);

		cal->rows = (const int8_t *)src[L1_AGC_B58].data + part(parts) * L1_AGC_ROW * L1_AGC_ROWS;
		cal->row = DEFAULT_ROW;
		i = L1_AGC_B285 + 1u;
		err = parse285(cal, src[L1_AGC_B285].data, src[L1_AGC_B285].size) ? 0 : -EINVAL;
	}
	if (err) {
		nominal(cal);
		cal->bad_block = (uint8_t)(i - 1u);
		return err;
	}
	cal->ok = true;
	return 0;
}

void l1_agc_temperature_dk(struct l1_agc_cal *cal, int dk) {
	int row = (dk - 2730 + 50) / 100;

	cal->row = (uint8_t)(row < 0 || dk < 2680 ? 0 : row > (int)L1_AGC_ROWS - 1 ? (int)L1_AGC_ROWS - 1 : row);
}

static int32_t row_at(const struct l1_agc_cal *cal, unsigned int i) {
	return cal->rows ? cal->rows[cal->row * L1_AGC_ROW + i] : 0;
}

static int32_t range_x8(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, unsigned int r) {
	return cal->range_offset[r][band] + cal->corr[r][index];
}

static int32_t step_x8(const struct l1_agc_cal *cal, int32_t step) {
	return cal->type == L1_AGC_RANGED ? 8 * (step - 6) : 16 * step + row_at(cal, (unsigned int)step);
}

static int32_t step_of(const struct l1_agc_cal *cal, uint16_t state) {
	int32_t step = (int32_t)L1HW_RF_GAIN_STEP(state), steps = cal->type == L1_AGC_RANGED ? STEPS_2 : STEPS_1;

	return step < steps ? step : steps - 1;
}

/* The PMB6270's strong signals read too low: the row's points from [1] to [2] dB, in quarter dB. */
static int32_t compression(const struct l1_agc_cal *cal, int32_t power) {
	int32_t from = row_at(cal, 1), n = (row_at(cal, 2) - from) * 4 + 5;

	if (!cal->rows || power < from * 8 || n < 5 || n > (int32_t)L1_AGC_COMPRESSION)
		return 0;
	int32_t i = (power - from * 8) / 2;

	return row_at(cal, (unsigned int)(3 + (i < n ? i : n - 1)));
}

int32_t l1_agc_power_x8(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                        int16_t level) {
	int32_t p;

	if (band >= L1HW_RF_BANDS || index >= L1HW_RF_CHANNELS)
		return L1_AGC_POWER_MAX;
	p = step_x8(cal, step_of(cal, state)) + range_x8(cal, band, index, state & BIT_RANGE ? 1u : 0u) +
	    cal->band_offset[band] - 2 * (int32_t)level;
	if (cal->type == L1_AGC_RANGED) {
		p += row_at(cal, 0) + (state & BIT_STAGE ? STAGE_X8 : 0);
		p += compression(cal, p);
	} else {
		p += 2 * cal->monitor_ref;
	}
	return p < 0 ? 0 : p > L1_AGC_POWER_MAX ? L1_AGC_POWER_MAX : p;
}

static int32_t clamp(int32_t v, int32_t low, int32_t high) {
	return v < low ? low : v > high ? high : v;
}

/* A mean taken at a speed: after so many of them the speed falls. */
static void hold(struct l1_agc_pace *pace, const uint8_t means[3]) {
	if (pace->count < means[pace->speed]) {
		pace->count += pace->count < 254u;
		return;
	}
	pace->speed = (uint8_t)(pace->speed ? pace->speed - 1u : 0u);
	pace->count = 0;
}

/* What of d (1/8 dB) a reading takes, in 1/64 dB. */
static int32_t share(const struct l1_agc_cal *cal, int32_t d, enum l1_agc_use use, struct l1_agc_pace *pace) {
	static const uint8_t WEIGHT[4][3] = {{16, 17, 18}, {17, 17, 19}, {18, 18, 19}, {18, 19, 20}};
	static const uint8_t HOLD[3] = {255, 4, 2};
	int32_t size = d < 0 ? -d : d;

	if (use == L1_AGC_MEAN && !cal->whole_mean) {
		unsigned int row = size < 40 ? 0 : size < 96 ? 1 : size < 144 ? 2 : 3, speed = pace->speed;

		if (row == 3u) {
			pace->speed = (uint8_t)(speed < 2u ? speed + 1u : 2u);
			pace->count = 0;
		} else {
			hold(pace, HOLD);
		}
		return d * WEIGHT[row][speed] / 16 * 8;
	}
	int shift = (size >= 48) + (size >= 36);

	if (use == L1_AGC_MEAN)
		shift = 3;
	else if (use == L1_AGC_SCAN_LATE)
		shift = 1;
	else
		shift += use == L1_AGC_CHANNEL ? size >= 60 : 1;
	return d * (1 << shift);
}

static uint16_t next_stepped(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
        int32_t taken) {
	unsigned int r = state & BIT_RANGE ? 1u : 0u;
	int32_t step = step_of(cal, state), rest = (int8_t)(state >> 8) - taken;
	int32_t now = range_x8(cal, band, index, r), on = range_x8(cal, band, index, 1u);
	unsigned int next = r;

	if (cal->ok)
		next = 8 * (step_x8(cal, step) + now) + rest > 8 * (on + cal->threshold[0][r][band]) ? 1u : 0u;
	rest += 8 * (now - range_x8(cal, band, index, next));
	int32_t moved = clamp(step + ((rest + 64) >> 7), 0, STEPS_1 - 1);

	rest = clamp(rest - (moved - step) * 128, -127, 127);
	return (uint16_t)((uint16_t)(rest & 0xFF) << 8 | (next ? BIT_RANGE : 0u) | (unsigned int)moved);
}

static uint16_t next_ranged(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
        int16_t level, int32_t weight) {
	int32_t power = l1_agc_power_x8(cal, band, index, state, level), step = step_of(cal, state);
	unsigned int range = power > cal->threshold[0][state & BIT_RANGE ? 1u : 0u][band];
	unsigned int stage = power > cal->threshold[1][state & BIT_STAGE ? 1u : 0u][band];
	int32_t off = row_at(cal, 0) + cal->corr[range][index] + cal->wanted[range][band] + step_x8(cal, step);

	step = clamp(step - off * weight / 16 / 8, 0, STEPS_2 - 1);
	return (uint16_t)((range ? BIT_RANGE : 0u) | (stage ? BIT_STAGE : 0u) | (unsigned int)step);
}

uint16_t l1_agc_next_for(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                         int16_t level, enum l1_agc_use use, struct l1_agc_pace *pace) {
	static const uint8_t WEIGHT[3] = {16, 20, 24}, HOLD[3] = {255, 2, 1};

	if (band >= L1HW_RF_BANDS || index >= L1HW_RF_CHANNELS)
		return state;
	if (cal->type == L1_AGC_RANGED) {
		int32_t weight = 16;

		if (use == L1_AGC_MEAN) {
			weight = WEIGHT[pace->speed];
			hold(pace, HOLD);
		}
		return next_ranged(cal, band, index, state, level, weight);
	}
	return next_stepped(cal, band, index, state,
	        share(cal, 2 * ((int32_t)level - cal->monitor_ref), use, pace));
}

uint16_t l1_agc_next(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                     int16_t level) {
	return l1_agc_next_for(cal, band, index, state, level, L1_AGC_IDLE, NULL);
}

int32_t l1_agc_scan_correction(const struct l1_agc_cal *cal, uint16_t state, int16_t level) {
	(void)cal;
	(void)state;
	(void)level;
	return 0;
}

uint16_t l1_agc_chip_bands(void) {
	return UINT16_MAX;
}

bool l1_agc_settled(const struct l1_agc_cal *cal, int16_t level, bool early) {
	int32_t off = 2 * ((int32_t)level - cal->monitor_ref);

	return cal->type == L1_AGC_RANGED || !cal->ok || (off < 0 ? -off : off) < (early ? 96 : 256);
}
