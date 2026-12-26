/* SPDX-License-Identifier: MIT */
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_pktpwr.h"
#include "l1_txpwr.h"

#define NONE       GSM_L1_PDCH_POWER_KEEP
#define T_AVG_MAX  25u  /* TS 45.008 table 5: the values above are reserved */
#define WINDOW_MIN 5u
#define C_BASE     384  /* 48 dB x 8 */
#define P_MAX      39

void l1_pktpwr_forget_level(struct l1_pktpwr *p) {
	p->c = 0;
	p->samples = 0;
	p->skip = false;
}

void l1_pktpwr_new(struct l1_pktpwr *p) {
	p->alpha = NONE;
	memset(p->gamma, NONE, sizeof(p->gamma));
}

void l1_pktpwr_reset(struct l1_pktpwr *p) {
	memset(p, 0, sizeof(*p));
	p->cell_alpha = NONE;
	l1_pktpwr_new(p);
}

static uint8_t at_most(uint8_t v, uint8_t max) {
	return v < max ? v : max;
}

void l1_pktpwr_orders(struct l1_pktpwr *p, const struct gsm_l1_pdch_power *o) {
	if (o->alpha != NONE)
		p->alpha = at_most(o->alpha, 10);
	for (unsigned int i = 0; i < 8; i++)
		if (o->gamma[i] != NONE)
			p->gamma[i] = o->gamma[i] & 0x1Fu;
	if (o->cell_alpha == NONE)
		return;
	p->cell_alpha = at_most(o->cell_alpha, 10);
	p->t_avg_w = at_most(o->t_avg_w, T_AVG_MAX);
	p->t_avg_t = at_most(o->t_avg_t, T_AVG_MAX);
	p->pb = o->pb & 0x0Fu;
	p->pc_meas_chan = o->pc_meas_chan & 1u;
	p->n_avg_i = at_most(o->n_avg_i, 15);
}

/* EL71 A0B1BB78, A0B1B75C: a running average over T_AVG_W, 2^(k/2)/6 multiframes, at least five. */
void l1_pktpwr_idle(struct l1_pktpwr *p, uint16_t power_x8, uint8_t n) {
	uint32_t window = ((p->t_avg_w & 1u ? 5793u : 4096u) << (p->t_avg_w >> 1)) / (6u * 4096u * (n ? n : 2u));

	if (window < WINDOW_MIN)
		window = WINDOW_MIN;
	p->samples++;
	if (window > p->samples)
		window = p->samples;
	p->c += (((int32_t)power_x8 << 16) - p->c) / (int32_t)window;
}

/* EL71 A0B1B80E and A0B1B86C: the weight 2^(-T_AVG_T/2) at every second block of the BCCH carrier's,
 * half of it at each block where the packet channel itself is measured. */
void l1_pktpwr_block(struct l1_pktpwr *p, uint16_t power_x8) {
	uint32_t weight = (p->t_avg_t & 1u ? 0xB505u : 0x10000u) >> (p->t_avg_t >> 1);

	if (p->pc_meas_chan) {
		weight >>= 1;
	} else {
		p->skip = !p->skip;
		if (p->skip)
			return;
	}
	if (!p->samples)
		p->c = (int32_t)power_x8 << 16;
	else
		p->c += (int32_t)(((int64_t)(((int32_t)power_x8 << 16) - p->c) * weight) >> 16);
	p->samples++;
}

uint16_t l1_pktpwr_pb(const struct l1_pktpwr *p, uint16_t power_x8) {
	uint16_t pb = (uint16_t)(p->pb * 16u); /* 2 dB steps below the BCCH carrier */

	return power_x8 > pb ? (uint16_t)(power_x8 - pb) : 0;
}

/* EL71 A0BB0FB6, A0BB0F2A and the level tables A0CAF7A5: gamma 0 is 39 dBm in the low bands and 36
 * in the high ones; the level is the one at or just above the power. */
uint8_t l1_pktpwr_pcl(const struct l1_pktpwr *p, uint8_t band, uint8_t tn, uint8_t max_cch) {
	bool high = band == L1HW_RF_DCS1800 || band == L1HW_RF_PCS1900;
	uint8_t limit = l1_txpwr_pcl(band, max_cch);
	uint8_t alpha = p->alpha != NONE ? p->alpha : p->cell_alpha;
	int32_t gamma = p->gamma[tn & 7u] == NONE ? 0 : 2 * p->gamma[tn & 7u];
	int32_t power, level;

	if (alpha == NONE || p->samples < 2)
		return limit;
	power = (((high ? 36 : 39) - gamma) * 80 - (C_BASE - (p->c >> 16)) * alpha) / 80;
	power = power < 0 ? 0 : power > P_MAX ? P_MAX : power;
	if (high)
		level = power >= 30 ? 0 : (30 - power) / 2;
	else
		level = power <= 5 ? 19 : (43 - power) / 2;
	return level > limit ? (uint8_t)level : limit;
}
