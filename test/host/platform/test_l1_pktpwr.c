/* SPDX-License-Identifier: MIT */
/* The packet uplink's power (TS 45.008 10.2.1) as EL71 A0BB0FB6 computes it, and its level C. */
#include <assert.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_pktpwr.h"

#define KEEP GSM_L1_PDCH_POWER_KEEP

static struct l1_pktpwr p;

static struct gsm_l1_pdch_power none(void) {
	struct gsm_l1_pdch_power o;

	memset(&o, KEEP, sizeof(o));
	return o;
}

static void assignment(uint8_t alpha, uint8_t tn, uint8_t gamma) {
	struct gsm_l1_pdch_power o = none();

	o.alpha = alpha;
	o.gamma[tn] = gamma;
	l1_pktpwr_orders(&p, &o);
}

static void cell(uint8_t alpha, uint8_t w, uint8_t t, uint8_t pb, uint8_t chan) {
	struct gsm_l1_pdch_power o = none();

	o.cell_alpha = alpha;
	o.t_avg_w = w;
	o.t_avg_t = t;
	o.pb = pb;
	o.pc_meas_chan = chan;
	l1_pktpwr_orders(&p, &o);
}

/* A cell received at -dbm. */
static void received(unsigned dbm) {
	l1_pktpwr_forget_level(&p);
	l1_pktpwr_idle(&p, (uint16_t)(dbm * 8), 2);
	l1_pktpwr_idle(&p, (uint16_t)(dbm * 8), 2);
}

static void check_power(void) {
	/* P = gamma0 - gamma - alpha (C + 48 dB), then the level at or just above it. */
	static const struct {
		uint8_t band, alpha, gamma, dbm, max, pcl;
	} want[] = {
		{L1HW_RF_GSM900, 0, 0, 60, 5, 5},       /* 39 dBm, the class's 33 */
		{L1HW_RF_GSM900, 0, 10, 60, 5, 12},     /* 19 dBm */
		{L1HW_RF_GSM900, 5, 10, 60, 5, 9},      /* 25 dBm */
		{L1HW_RF_GSM900, 10, 10, 60, 5, 6},     /* 31 dBm */
		{L1HW_RF_GSM900, 10, 31, 48, 5, 19},    /* below the lowest */
		{L1HW_RF_GSM900, 10, 10, 60, 10, 10},   /* never above MS_TXPWR_MAX_CCH */
		{L1HW_RF_GSM850, 5, 10, 60, 5, 9},
		{L1HW_RF_DCS1800, 0, 10, 60, 0, 7},     /* 16 dBm */
		{L1HW_RF_DCS1800, 10, 10, 60, 0, 1},    /* 28 dBm */
		{L1HW_RF_DCS1800, 10, 0, 60, 0, 0},
		{L1HW_RF_DCS1800, 0, 31, 60, 0, 15},
		{L1HW_RF_DCS1800, 0, 10, 60, 29, 7},    /* 29: 36 dBm, the class's 30 */
		{L1HW_RF_PCS1900, 0, 10, 60, 3, 7},
		{L1HW_RF_PCS1900, 0, 0, 60, 3, 3},
	};

	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		l1_pktpwr_reset(&p);
		received(want[i].dbm);
		assignment(want[i].alpha, 3, want[i].gamma);
		assert(l1_pktpwr_pcl(&p, want[i].band, 3, want[i].max) == want[i].pcl);
	}
}

static void check_validity(void) {
	l1_pktpwr_reset(&p);
	received(60);
	assert(l1_pktpwr_pcl(&p, L1HW_RF_GSM900, 3, 7) == 7); /* no alpha */
	cell(5, 0, 0, 0, 0);
	assignment(KEEP, 3, 10);
	assert(l1_pktpwr_pcl(&p, L1HW_RF_GSM900, 3, 7) == 9);  /* the cell's alpha */
	assert(l1_pktpwr_pcl(&p, L1HW_RF_GSM900, 4, 7) == 7);  /* each timeslot its gamma */
	assignment(0, 4, 12);
	assert(l1_pktpwr_pcl(&p, L1HW_RF_GSM900, 3, 7) == 12); /* the assignment's alpha before it */
	assert(l1_pktpwr_pcl(&p, L1HW_RF_GSM900, 4, 7) == 14);
	l1_pktpwr_new(&p);
	assert(l1_pktpwr_pcl(&p, L1HW_RF_GSM900, 3, 7) == 7);
	assignment(5, 3, 10);
	assert(l1_pktpwr_pcl(&p, L1HW_RF_GSM900, 3, 7) == 9); /* C goes on */
	l1_pktpwr_forget_level(&p);
	assert(l1_pktpwr_pcl(&p, L1HW_RF_GSM900, 3, 7) == 7);
	l1_pktpwr_idle(&p, 480, 2);
	assert(l1_pktpwr_pcl(&p, L1HW_RF_GSM900, 3, 7) == 7); /* one sample isn't enough */
	l1_pktpwr_idle(&p, 480, 2);
	assert(l1_pktpwr_pcl(&p, L1HW_RF_GSM900, 3, 7) == 9);
}

static int c8(void) { return p.c >> 16; }

static void check_filter(void) {
	/* The first samples: their mean. Then one fifth each at the shortest window. */
	l1_pktpwr_reset(&p);
	cell(5, 0, 0, 0, 0);
	for (unsigned i = 1; i <= 5; i++)
		l1_pktpwr_idle(&p, (uint16_t)(i * 100), 2);
	assert(c8() == 299 || c8() == 300);
	l1_pktpwr_idle(&p, 800, 2);
	assert(c8() == 399 || c8() == 400);

	/* T_AVG_W 12: 64/6 multiframes, five periods of two. 14 of 9: still five; 14 of 2: ten. */
	l1_pktpwr_reset(&p);
	cell(5, 14, 0, 0, 0);
	for (unsigned i = 0; i < 20; i++)
		l1_pktpwr_idle(&p, 400, 2);
	l1_pktpwr_idle(&p, 500, 2);
	assert(c8() == 410 || c8() == 409);
	l1_pktpwr_idle(&p, (uint16_t)(c8() + 100), 9);
	assert(c8() >= 428 && c8() <= 430);

	/* In transfer every second block of the BCCH carrier, all of it at T_AVG_T 0, half at 2. */
	l1_pktpwr_reset(&p);
	cell(5, 0, 0, 0, 0);
	l1_pktpwr_idle(&p, 400, 2);
	l1_pktpwr_idle(&p, 400, 2);
	l1_pktpwr_block(&p, 600);
	assert(c8() == 400);
	l1_pktpwr_block(&p, 600);
	assert(c8() == 600);
	cell(5, 0, 2, 0, 0);
	l1_pktpwr_block(&p, 400);
	l1_pktpwr_block(&p, 400);
	assert(c8() == 500);

	/* The packet channel measured itself: each block at half the weight, less Pb. */
	cell(5, 0, 0, 3, 1);
	l1_pktpwr_block(&p, 700);
	assert(c8() == 600);
	assert(l1_pktpwr_pb(&p, 700) == 700 - 6 * 8 && l1_pktpwr_pb(&p, 20) == 0);
}

int main(void) {
	check_power();
	check_validity();
	check_filter();
	return 0;
}
