/* SPDX-License-Identifier: MIT */
/*
 * The transmit power's calibration layouts and the stock's rules (l1_txpwr.h; doc/hw/
 * gsm-l1-calibration.md facts 18-21 and 30-38). Pure: no hardware, no globals.
 */
#include <errno.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_txpwr.h"

enum {
	TX_APC1,
	TX_APC2,
	TX_APC3,
	TX_APC4,
	TX_PCL,
	TX_RAMP,
	TX_CHAN,
	TX_THRESH,
	TX_AMLOOP,
	TX_FIXED
};

const uint16_t l1_tx_block_id[L1_TX_BLOCKS] = {1, 2, 3, 4, 5, 6, 7, 15, 27, 28};

#define TX_VERSION    0x4Bu /* 'K' */
#define TX_PCLS       32u
#define TX_BANDS      4u
#define APC_ONE_MOD   (2u * L1_TXPWR_APC_DACS)
#define MAP_SET       0x200u /* bytes: [set][modulation][band][pcl], u16 each */
#define MAP_MOD       0x100u
#define PROFILE_BYTES 32u
#define PROFILE_TOP   15u
#define CHAN_MOD      0x3CCu
#define CHAN_SET      0x798u
#define AM_LOOP_PAIRS 0x0Cu /* block 27: the pairs' offset (gsm-l1-rf.md fact 25) */

#define MAP_PROFILE(v)  ((v) & 0xFFFu)
#define MAP_CHAN_CORR   0x1000u
#define MAP_BATTERY     0x4000u
#define MAP_TEMPERATURE 0x8000u

static uint16_t u16(const uint8_t *p) {
	return (uint16_t)(p[0] | p[1] << 8);
}

static bool size_ok(unsigned int b, uint32_t size) {
	switch (b) {
		case TX_APC1:
		case TX_APC2:
		case TX_APC3:
		case TX_APC4:
			return size == 2u * APC_ONE_MOD || size == APC_ONE_MOD;
		case TX_PCL:
			return size == 0x100u || size == 0x200u || size == 0x400u;
		case TX_RAMP:
			return size >= PROFILE_BYTES && size % PROFILE_BYTES == 0;
		case TX_CHAN:
			return size == CHAN_MOD || size == CHAN_SET || size == 2u * CHAN_SET;
		case TX_THRESH:
			return size == 12u;
		default:
			return size == 28u;
	}
}

int l1_txpwr_parse(enum l1hw_rf_tx_layout layout,
        const struct l1_agc_src src[L1_TX_BLOCKS], struct l1_txpwr_cal *cal, unsigned int *bad) {
	bool hd165 = layout == L1HW_RF_TX_S68;

	memset(cal, 0, sizeof(*cal));
	for (unsigned int b = 0; b < L1_TX_BLOCKS; b++) {
		*bad = b;
		if (hd165 && (b == TX_AMLOOP || b == TX_FIXED))
			continue;
		if (hd165 && ((b == TX_PCL && src[b].size > MAP_SET) ||
		        (b == TX_CHAN && src[b].size > CHAN_SET)))
			return -EINVAL;
		if (!src[b].found || !src[b].data) {
			/* GSM 850: the band doesn't transmit (fact 25); block 28: the sensors decide */
			if (b == TX_APC4 || b == TX_FIXED)
				continue;
			return -ENOENT;
		}
		if (b == TX_FIXED) { /* any version, as the stock */
			if (src[b].size < 2u)
				return -EINVAL;
			cal->fixed = true;
			cal->fixed_high = src[b].data[0] != 0;
			cal->fixed_set = src[b].data[1];
			continue;
		}
		if (src[b].version != (b == TX_AMLOOP ? 1u : TX_VERSION) || !size_ok(b, src[b].size))
			return -EINVAL;
	}
	for (unsigned int band = 0; band < TX_BANDS; band++) {
		if (hd165 && band == L1HW_RF_GSM850)
			continue;
		cal->apc[band] = src[TX_APC1 + band].found ? src[TX_APC1 + band].data : NULL;
		cal->apc_size[band] = cal->apc[band] ? src[TX_APC1 + band].size : 0;
	}
	cal->map = src[TX_PCL].data;
	cal->map_size = src[TX_PCL].size;
	cal->prof = src[TX_RAMP].data;
	cal->profiles = src[TX_RAMP].size / PROFILE_BYTES;
	cal->chan = src[TX_CHAN].data;
	cal->chan_size = src[TX_CHAN].size;
	cal->two_sets = cal->map_size == 2u * MAP_SET;
	/* Two sets need the channel block of two sets too, or the stock keeps to set 0 (fact 30). */
	if (cal->chan_size != 2u * CHAN_SET)
		cal->two_sets = false;
	for (unsigned int i = 0; i < 6; i++)
		cal->thresh[i] = u16(src[TX_THRESH].data + 2 * i);
	for (unsigned int i = 0; !hd165 && i < 4; i++) {
		cal->am_loop[i][0] = u16(src[TX_AMLOOP].data + AM_LOOP_PAIRS + 4 * i);
		cal->am_loop[i][1] = u16(src[TX_AMLOOP].data + AM_LOOP_PAIRS + 4 * i + 2);
	}

	if (hd165) {
		/* Reject a damaged sensor table before the first window. */
		for (unsigned int i = 0; i < 6; i += 3)
			if (cal->thresh[i + 1] <= cal->thresh[i] + 2u * cal->thresh[i + 2]) {
				*bad = TX_THRESH;
				return -EINVAL;
			}
	}
	*bad = TX_PCL;
	for (uint32_t e = 0; e < cal->map_size / 2u; e++) {
		uint16_t v = u16(cal->map + 2 * e);

		if ((e / TX_PCLS) % TX_BANDS >= 3u)
			continue;
		if (MAP_PROFILE(v) >= cal->profiles)
			return -EINVAL;
		if (hd165 && e < MAP_MOD / 2u) {
			/* Every sensor state must resolve to a complete GMSK ramp. */
			unsigned int last = MAP_PROFILE(v) + ((v & MAP_BATTERY) ?
			        ((v & MAP_TEMPERATURE) ? 8u : 2u) : ((v & MAP_TEMPERATURE) ? 2u : 0u));
			if (last >= cal->profiles || last > 0xFFFu)
				return -EINVAL;
			for (unsigned int i = MAP_PROFILE(v) * PROFILE_BYTES; i < (last + 1) * PROFILE_BYTES; i++)
				if (cal->prof[i] >= L1_TXPWR_APC_DACS) {
					*bad = TX_RAMP;
					return -EINVAL;
				}
		}
	}
	*bad = 0;
	cal->ok = true;
	return 0;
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
 * battery's, both three times the battery's plus the temperature's. */
static unsigned int shift(uint16_t v, const struct l1_txpwr_cond *c) {
	if (!(v & (MAP_TEMPERATURE | MAP_BATTERY)))
		return 0;
	if (!(v & MAP_BATTERY))
		return c->temp;
	if (!(v & MAP_TEMPERATURE))
		return c->battery;
	return 3u * c->battery + c->temp;
}

static int dac(const struct l1_txpwr_cal *cal, uint8_t band, unsigned int index, uint16_t *out) {
	if (index >= L1_TXPWR_APC_DACS)
		return -EINVAL;
	*out = u16(cal->apc[band] + 2 * index);
	return 0;
}

/* The channel's correction of the top level, in DAC steps (fact 32): a sign-and-magnitude nibble.
 */
static int channel_steps(const struct l1_txpwr_cal *cal, const struct l1_txpwr_cond *c) {
	uint32_t at = (cal->two_sets ? c->set * CHAN_SET : 0u) + c->channel;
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

	if (!cal->ok || band >= TX_BANDS || !cal->apc[band] || pcl >= TX_PCLS)
		return -EINVAL;
	if (cal->fixed) {
		fixed.set = cal->two_sets ? cal->fixed_set : 0;
		fixed.ant_det = cal->fixed_high;
	}
	/* Never substitute zero correction for an invalid carrier or select a
	 * different power profile for an out-of-range sensor state. */
	if (c->channel >= L1_TXPWR_CHANNELS || c->temp > 2 || c->battery > 2 || c->set > 1 ||
	        (cal->two_sets ? c->set * CHAN_SET : 0u) + c->channel >= cal->chan_size)
		return -EINVAL;
	at = (cal->two_sets ? c->set * MAP_SET : 0u) + band * 2u * TX_PCLS + pcl * 2u;
	if (at + 2u > cal->map_size)
		return -EINVAL;
	v = u16(cal->map + at);
	profile = MAP_PROFILE(v) + shift(v, c);
	if (profile > 0xFFFu || profile >= cal->profiles)
		return -EINVAL;
	p = cal->prof + profile * PROFILE_BYTES;
	out->profile = (uint16_t)profile;
	for (unsigned int i = 0; i < L1_TXPWR_RAMP; i++)
		if (dac(cal, band, p[i], &out->up[i]) ||
		        dac(cal, band, p[L1_TXPWR_RAMP + i], &out->down[i]))
			return -EINVAL;
	if ((v & MAP_CHAN_CORR) && p[PROFILE_TOP] != 0) {
		int top = (int)p[PROFILE_TOP] + channel_steps(cal, c);

		if (top < 0 || dac(cal, band, (unsigned int)top, &out->up[PROFILE_TOP]))
			return -EINVAL;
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

int l1_tx_cal_check(enum l1hw_rf_tx_layout layout,
        const struct l1_agc_src src[L1_TX_BLOCKS], unsigned int *bad) {
	struct l1_txpwr_cal cal;

	return l1_txpwr_parse(layout, src, &cal, bad);
}
