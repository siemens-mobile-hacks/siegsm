/* SPDX-License-Identifier: MIT */
/*
 * The transmit power's calibration layouts and the stock's rules (l1_txpwr.h; doc/hw/
 * gsm-l1-calibration.md facts 18-21 and 30-38). Pure: no hardware, no globals.
 */
#include <errno.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_txpwr.h"

#define PROFILE_TOP   15u

#define MAP_CHAN_CORR   0x1000u
#define MAP_BATTERY     0x4000u
#define MAP_TEMPERATURE 0x8000u

static uint16_t u16(const uint8_t *p) {
	return (uint16_t)(p[0] | p[1] << 8);
}

uint8_t l1_txpwr_pcl(uint8_t band, uint8_t pcl) {
	pcl &= 0x1Fu;
	switch (band) {
		case L1HW_RF_DCS1800:
			return pcl <= 15u ? pcl : pcl >= 29u ? 0u : 15u;
		case L1HW_RF_PCS1900:
			return pcl <= 15u ? pcl : pcl >= 22u ? 0u : 15u;
		default:
			return pcl < 5u ? 5u : pcl > 19u ? 19u : pcl;
	}
}

uint8_t l1_txpwr_toward(uint8_t band, uint8_t cur, uint8_t target) {
	cur = l1_txpwr_pcl(band, cur);
	target = l1_txpwr_pcl(band, target);
	return cur < target ? cur + 1u : cur > target ? cur - 1u : cur;
}

unsigned int l1_txpwr_channel(uint8_t band, uint16_t arfcn) {
	switch (band) {
		case L1HW_RF_GSM900:
			if (arfcn <= 124)
				return arfcn ? arfcn : 125u; /* the stocks' order: 1-124, 0, 975-1023 */
			return arfcn >= 975 && arfcn <= 1023 ? 126u + (arfcn - 975u) : L1_TXPWR_CHANNELS;
		case L1HW_RF_DCS1800:
			return arfcn >= 512 && arfcn <= 885 ? 175u + (arfcn - 512u) : L1_TXPWR_CHANNELS;
		case L1HW_RF_PCS1900:
			return arfcn >= 512 && arfcn <= 810 ? 549u + (arfcn - 512u) : L1_TXPWR_CHANNELS;
		case L1HW_RF_GSM850:
			return arfcn >= 128 && arfcn <= 251 ? 848u + (arfcn - 128u) : L1_TXPWR_CHANNELS;
		default:
			return L1_TXPWR_CHANNELS;
	}
}

/* The profile's shift by the states (fact 33): bit 15 alone the temperature's, bit 14 alone the
 * battery's, both the battery's times the temperature's states, plus the temperature's. */
static unsigned int shift(const struct l1_txpwr_cal *cal, uint16_t v, const struct l1_txpwr_cond *c) {
	if (!(v & (MAP_TEMPERATURE | MAP_BATTERY)))
		return 0;
	if (!(v & MAP_BATTERY))
		return c->temp;
	if (!(v & MAP_TEMPERATURE))
		return c->battery;
	return cal->temp_states * c->battery + c->temp;
}

static int dac(const struct l1_txpwr_cal *cal, uint8_t band, unsigned int index, uint16_t *out) {
	if (index >= cal->apc_dacs)
		return -EINVAL;
	*out = u16(cal->apc[band] + 2 * index);
	return 0;
}

/* The channel's correction of the top level, in DAC steps (fact 32): a sign-and-magnitude nibble.
 */
static int channel_steps(const struct l1_txpwr_cal *cal, const struct l1_txpwr_cond *c) {
	uint32_t at = (cal->two_sets ? c->set * L1_TXPWR_CHAN_SET : 0u) + c->channel;
	unsigned int n;

	n = cal->chan[at];
	if (c->ant_det)
		n >>= 4;
	return (n & 8u) ? -(int)(n & 7u) : (int)(n & 7u);
}

int l1_txpwr_ramp(const struct l1_txpwr_cal *cal, uint8_t band, uint8_t pcl,
        const struct l1_txpwr_cond *cond, struct l1_txpwr_ramp *out) {
	struct l1_txpwr_cond fixed = *cond;
	const struct l1_txpwr_cond *c = &fixed;
	uint32_t at;
	uint16_t v;
	unsigned int profile;
	const uint8_t *p;

	if (!cal->ok || band >= L1_TXPWR_BANDS || !cal->apc[band] || pcl >= L1_TXPWR_PCLS)
		return -EINVAL;
	if (cal->fixed) {
		fixed.set = cal->two_sets ? cal->fixed_set : 0;
		fixed.ant_det = cal->fixed_high;
	}
	/* Never substitute zero correction for an invalid carrier or select a
	 * different power profile for an out-of-range sensor state. */
	if (c->channel >= L1_TXPWR_CHANNELS || c->temp >= cal->temp_states || c->battery > 2 || c->set > 1 ||
	        (cal->two_sets ? c->set * L1_TXPWR_CHAN_SET : 0u) + c->channel >= cal->chan_size)
		return -EINVAL;
	at = (cal->two_sets ? c->set * L1_TXPWR_MAP_SET : 0u) + band * 2u * L1_TXPWR_PCLS + pcl * 2u;
	if (at + 2u > cal->map_size)
		return -EINVAL;
	v = u16(cal->map + at);
	profile = L1_TXPWR_PROFILE(v) + shift(cal, v, c);
	if (profile > 0xFFFu || profile >= cal->profiles)
		return -EINVAL;
	p = cal->prof + profile * L1_TXPWR_PROFILE_BYTES;
	out->profile = (uint16_t)profile;
	for (unsigned int i = 0; i < L1_TXPWR_RAMP; i++)
		if (dac(cal, band, p[i], &out->up[i]) ||
		        dac(cal, band, p[L1_TXPWR_RAMP + i], &out->down[i]))
			return -EINVAL;
	if ((v & MAP_CHAN_CORR) && p[PROFILE_TOP] != 0) {
		int top = (int)p[PROFILE_TOP] + channel_steps(cal, c);

		if (top < 0 || dac(cal, band, (unsigned int)top, &out->up[PROFILE_TOP]))
			return -EINVAL;
		if (L1_TXPWR_CORRECTS_FALL)
			out->down[0] = out->up[PROFILE_TOP];
	}
	return 0;
}

unsigned int l1_txpwr_monitor(unsigned int raw, int value, const uint16_t thr[3]) {
	int width = (int)thr[1] - (int)thr[0];
	int base = 2 * (int)thr[0] - (int)thr[1];
	int step = thr[2];
	int v = value < base ? base : value;
	int lower;

	if (width <= 0 || width <= 2 * step)
		return raw;
	lower = (width * (int)raw + base - step) & 0xFFFF;
	if (v < lower)
		return (unsigned int)((v - base + step) / width);
	if (v > lower + width + 2 * step)
		return (unsigned int)((v - base + step - 1) / width);
	return raw;
}
