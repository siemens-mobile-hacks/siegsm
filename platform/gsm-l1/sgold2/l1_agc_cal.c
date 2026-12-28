/* SPDX-License-Identifier: MIT */
/*
 * The receive calibration's layouts (doc/hw/gsm-l1-calibration.md facts 3-5) and the stock's gain
 * rule (gsm-l1-rf.md facts 12-13). Pure: no hardware, no globals.
 */
#include <errno.h>
#include <string.h>

#include "l1_agc.h"
#include "l1_txpwr.h"

const uint16_t l1_agc_block_id[L1_AGC_BLOCKS] = {55, 56, 58, 285};

static const uint32_t BLOCK_SIZE[L1_AGC_BLOCKS] = {56, 648, 720, 88};

#define FORMAT          1u
#define CH_BAND_BYTES   156u /* EELITE 56: after a 24-byte header, 3 records a band */
#define CH_HEADER       24u
#define CH_RECORD_BYTES 52u  /* u16 count, u16, 12 x u16 ARFCN, 12 x s16 correction */
#define CH_POINTS_MAX   12u
#define NOMINAL_ROW     4u   /* EELITE 58: the row of the nominal gains */
#define MONITOR_BASE    800
#define CAL58_ROW_BYTES 64u
#define HD165_REF       225 /* board-s68.md, "Power and gain" */
#define HD165_BANDS     3u  /* GSM 900, DCS 1800, PCS 1900 */
#define HD165_BAND_MASK 0x1Bu

static unsigned int ranges(const struct l1_agc_cal *cal) {
	return cal->hd165 ? 2u : L1_AGC_RANGES;
}

static uint16_t u16(const uint8_t *p) {
	return (uint16_t)(p[0] | p[1] << 8);
}

static int16_t s16(const uint8_t *p) {
	return (int16_t)u16(p);
}

/* The calibration position of an ARFCN in its band, or -1. */
static int arfcn_position(uint8_t band, uint16_t arfcn) {
	switch (band) {
		case L1HW_RF_GSM900:
			if (arfcn >= 975 && arfcn <= 1023)
				return arfcn - 975;
			return arfcn <= 124 ? arfcn + 49 : -1;
		case L1HW_RF_DCS1800:
			return arfcn >= 512 && arfcn <= 885 ? arfcn - 512 : -1;
		case L1HW_RF_PCS1900:
			return arfcn >= 512 && arfcn <= 810 ? arfcn - 512 : -1;
		case L1HW_RF_GSM850:
			return arfcn >= 128 && arfcn <= 251 ? arfcn - 128 : -1;
		default:
			return -1;
	}
}

static int32_t floor_div(int32_t a, int32_t b) {
	int32_t q = a / b;

	return (a % b != 0 && (a < 0) != (b < 0)) ? q - 1 : q;
}

/* One range of a band: the points run from the band's first position to its last, increasing;
 * between them the correction is interpolated and rounded down (fact 4). */
static bool channel_record(struct l1_agc_cal *cal, uint8_t band, unsigned int range, const uint8_t *r) {
	unsigned int n = u16(r);
	int pos[CH_POINTS_MAX];
	unsigned int lower = 0;
	int last = (int)l1_agc_positions(band) - 1;

	if (n < 2 || n > CH_POINTS_MAX)
		return false;
	for (unsigned int i = 0; i < n; i++) {
		pos[i] = arfcn_position(band, u16(r + 4 + 2 * i));
		if (pos[i] < 0 || (i > 0 && pos[i] <= pos[i - 1]))
			return false;
	}
	if (pos[0] != 0 || pos[n - 1] != last)
		return false;
	for (int p = 0; p <= last; p++) {
		while (lower + 1 < n && p >= pos[lower + 1])
			lower++;
		int32_t c0 = s16(r + 28 + 2 * lower);
		int32_t v = c0 * 65536;

		if (lower + 1 < n) {
			int32_t c1 = s16(r + 28 + 2 * (lower + 1));
			v += (p - pos[lower]) * ((c1 - c0) * 65536 / (pos[lower + 1] - pos[lower]));
		}
		cal->corr[range][l1_agc_position_index(band, (unsigned int)p)] = (int16_t)floor_div(v, 65536);
	}
	return true;
}

static bool parse55(struct l1_agc_cal *cal, const uint8_t *d) {
	if (u16(d) != FORMAT || u16(d + 14) != ranges(cal))
		return false;
	for (unsigned int b = 0; b < L1HW_RF_BANDS; b++) {
		const uint8_t *p = d + 24 + 8 * b;

		for (unsigned int r = 0; r < L1_AGC_RANGES; r++)
			cal->band[b].range_offset[r] = s16(p + 2 * r);
		cal->band[b].band_offset = s16(p + 6);
	}
	return true;
}

static bool parse56(struct l1_agc_cal *cal, const uint8_t *d) {
	if (cal->hd165 && u16(d + 14) != ranges(cal))
		return false;
	for (unsigned int b = 0; b < (cal->hd165 ? HD165_BANDS : L1HW_RF_BANDS); b++)
		for (unsigned int r = 0; r < ranges(cal); r++)
			if (!channel_record(cal, (uint8_t)b, r, d + CH_HEADER + CH_BAND_BYTES * b + CH_RECORD_BYTES * r))
				return false;
	return true;
}

static bool parse58(struct l1_agc_cal *cal, const uint8_t *d) {
	if (u16(d) != FORMAT)
		return false;
	for (unsigned int s = 0; s < L1_AGC_STEPS; s++)
		cal->gain_x8[s] = (int16_t)(16 * (int)s + (int8_t)d[12 + CAL58_ROW_BYTES * NOMINAL_ROW + s]);
	for (unsigned int r = 0; r < L1_AGC_ROWS && cal->hd165; r++)
		memcpy(cal->rows[r], d + 12 + CAL58_ROW_BYTES * r, L1_AGC_STEPS);
	return true;
}

static bool parse285(struct l1_agc_cal *cal, const uint8_t *d) {
	if (u16(d) != FORMAT || u16(d + 12) != ranges(cal) || (!cal->hd165 && u16(d + 10) < MONITOR_BASE))
		return false;
	cal->monitor_ref = cal->hd165 ? HD165_REF : (int16_t)(u16(d + 10) - MONITOR_BASE);
	for (unsigned int b = 0; b < L1HW_RF_BANDS; b++) {
		cal->band[b].r0_enter = s16(d + 16 + 4 * b);
		cal->band[b].r0_leave = s16(d + 18 + 4 * b);
		/* the bsp's naming: the pair's first is where range 2 is left, the second where entered */
		cal->band[b].r2_leave = s16(d + 32 + 4 * b);
		cal->band[b].r2_enter = s16(d + 34 + 4 * b);
	}
	return true;
}

static void nominal(struct l1_agc_cal *cal) {
	memset(cal->band, 0, sizeof(cal->band));
	memset(cal->corr, 0, sizeof(cal->corr));
	cal->monitor_ref = cal->hd165 ? HD165_REF : 0;
	for (unsigned int s = 0; s < L1_AGC_STEPS; s++)
		cal->gain_x8[s] = (int16_t)(16 * s);
}

int l1_agc_parse(const struct l1_agc_src src[L1_AGC_BLOCKS], struct l1_agc_cal *cal) {
	static bool (*const PARSE[L1_AGC_BLOCKS])(struct l1_agc_cal *, const uint8_t *) = {
	        parse55, parse56, parse58, parse285};

	cal->hd165 = l1hw_rf_tx_layout() == L1HW_RF_TX_S68;
	cal->temp_raw = cal->row = 0;
	cal->ok = false;
	for (unsigned int i = 0; i < L1_AGC_BLOCKS; i++) {
		const struct l1_agc_src *s = &src[i];
		int err = 0;

		if (!s->found || !s->data)
			err = -ENOENT;
		else if (s->version != L1_AGC_VERSION || s->size != BLOCK_SIZE[i] || !PARSE[i](cal, s->data))
			err = -EINVAL;
		if (err) {
			nominal(cal);
			cal->bad_block = (uint8_t)i;
			return err;
		}
	}
	cal->ok = true;
	return 0;
}

void l1_agc_temperature_dk(struct l1_agc_cal *cal, int dk) {
	/* S68v52 A0D78508: base 2525, width 10, hysteresis 2. */
	static const uint16_t thresholds[3] = {2535, 2545, 2};

	if (!cal->ok || !cal->hd165)
		return;
	cal->temp_raw = l1_txpwr_monitor(cal->temp_raw, dk, thresholds);
	cal->row = (uint8_t)(cal->temp_raw >= 100u ? 10u : (cal->temp_raw + 5u) / 10u);
}

static int32_t step_x8(const struct l1_agc_cal *cal, unsigned int step) {
	return cal->hd165 && cal->ok ? 16 * (int32_t)step + cal->rows[cal->row][step] : cal->gain_x8[step];
}

/* The HD155165BP's state has its range in bit 7 only, as on the C75. */
static unsigned int range_of(const struct l1_agc_cal *cal, uint16_t state) {
	return cal->hd165 ? (state >> 7) & 1u : L1HW_RF_GAIN_RANGE(state) % L1_AGC_RANGES;
}

static int32_t gain_x8(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state) {
	unsigned int range = range_of(cal, state);
	unsigned int step = L1HW_RF_GAIN_STEP(state);

	if (step >= L1_AGC_STEPS)
		step = L1_AGC_STEPS - 1;
	return step_x8(cal, step) + cal->corr[range][index] + cal->band[band].range_offset[range] +
	       cal->band[band].band_offset + cal->monitor_ref * 2;
}

int32_t l1_agc_power_x8(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                        int16_t level) {
	int32_t p;

	if (band >= L1HW_RF_BANDS || index >= L1HW_RF_CHANNELS)
		return L1_AGC_POWER_MAX;
	p = gain_x8(cal, band, index, state) - 2 * (int32_t)level;
	return p < 0 ? 0 : p > L1_AGC_POWER_MAX ? L1_AGC_POWER_MAX : p;
}

static int32_t clamp(int32_t v, int32_t low, int32_t high) {
	return v < low ? low : v > high ? high : v;
}

/* The HD155165BP's rule (S68v52 A0BC34B4), the C75's: a step is 128 of the residual's units. */
static uint16_t next_stepped(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
        int16_t level, enum l1_agc_use use) {
	const struct l1_agc_band *b = &cal->band[band];
	unsigned int range = range_of(cal, state);
	int32_t step = clamp(L1HW_RF_GAIN_STEP(state), 0, (int32_t)L1_AGC_STEPS - 1);
	int32_t d = 2 * ((int32_t)level - cal->monitor_ref), size = d < 0 ? -d : d;
	int shift = use == L1_AGC_MEAN ? 3 : use == L1_AGC_SCAN_LATE ? 1 : 1 + (size >= 36) + (size >= 48);
	int32_t rest = (int8_t)(state >> 8) - d * (1 << shift);
	const int32_t offset[2] = {b->range_offset[0] + cal->corr[0][index], b->range_offset[1] + cal->corr[1][index]};
	int32_t now = offset[range], threshold = (range ? b->r0_leave : b->r0_enter) + cal->corr[1][index];

	if (cal->ok)
		range = 8 * (step_x8(cal, (unsigned int)step) + now - threshold) + rest > 0;
	rest += 8 * (now - offset[range]);
	int32_t moved = clamp(step + ((rest + 64) >> 7), 0, (int32_t)L1_AGC_STEPS - 1);

	rest = clamp(rest - (moved - step) * 128, -127, 127);
	return (uint16_t)((uint16_t)(rest & 0xFF) << 8 | range << 7 | (unsigned int)moved);
}

/* The other chips' three ranges (A0B220FE). */
static uint16_t next_ranged(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
        int16_t level) {
	const struct l1_agc_band *b = &cal->band[band];
	unsigned int range = L1HW_RF_GAIN_RANGE(state) % L1_AGC_RANGES;
	int32_t step = (int32_t)L1HW_RF_GAIN_STEP(state);
	int32_t power = l1_agc_power_x8(cal, band, index, state, level);
	unsigned int next = range;

	if (power < b->r0_leave) {
		if (power < b->r0_enter)
			next = 0;
		else if (range > 1)
			next = 1;
	} else if (power < b->r2_enter) {
		if (power < b->r2_leave || range == 0)
			next = 1;
	} else {
		next = 2;
	}
	if (!cal->ok)
		next = range;

	int32_t delta = b->range_offset[range] + cal->corr[range][index] - b->range_offset[next] -
	                cal->corr[next][index] + (int8_t)(state >> 8) - 2 * ((int32_t)level - cal->monitor_ref);
	int32_t sd = (delta + 4) >> 4;
	int32_t ns = step + sd;

	if (ns < 0) {
		sd -= ns;
		ns = 0;
	}
	if (ns > (int32_t)L1_AGC_STEPS - 1) {
		sd -= ns - ((int32_t)L1_AGC_STEPS - 1);
		ns = L1_AGC_STEPS - 1;
	}
	int32_t residual = delta - sd * 16;
	if (residual < -127)
		residual = -127;
	if (residual > 127)
		residual = 127;
	return (uint16_t)((uint16_t)(residual & 0xFF) << 8 | L1HW_RF_GAIN(next, (unsigned int)ns));
}

bool l1_agc_settled(const struct l1_agc_cal *cal, int16_t level, bool early) {
	int32_t off = 2 * ((int32_t)level - cal->monitor_ref);

	return !cal->ok || (off < 0 ? -off : off) < (early ? 96 : 256);
}

uint16_t l1_agc_next_for(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                         int16_t level, enum l1_agc_use use, struct l1_agc_pace *pace) {
	(void)pace;
	if (band >= L1HW_RF_BANDS || index >= L1HW_RF_CHANNELS)
		return state;
	return cal->hd165 ? next_stepped(cal, band, index, state, level, use)
	                  : next_ranged(cal, band, index, state, level);
}

uint16_t l1_agc_next(const struct l1_agc_cal *cal, uint8_t band, unsigned int index, uint16_t state,
                     int16_t level) {
	return l1_agc_next_for(cal, band, index, state, level, L1_AGC_IDLE, NULL);
}

/* S68v52 A0BC3B0E: a reading at the highest gain counts with its distance from the reference. */
int32_t l1_agc_scan_correction(const struct l1_agc_cal *cal, uint16_t state, int16_t level) {
	return cal->hd165 && (state & 0xBFu) == 0xADu ? -2 * ((int32_t)level - cal->monitor_ref) : 0;
}

uint16_t l1_agc_chip_bands(void) {
	return l1hw_rf_tx_layout() == L1HW_RF_TX_S68 ? HD165_BAND_MASK : UINT16_MAX;
}
