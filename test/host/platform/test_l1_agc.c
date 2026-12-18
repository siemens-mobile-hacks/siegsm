/* SPDX-License-Identifier: MIT */
/*
 * platform/gsm-l1's receive calibration (l1_agc_cal.c): the block layouts on blocks built here,
 * the nominal fallback, the gain rule; with FW89_FULLFLASH_<BOARD> set (read only), the phone's own
 * EELITE 55/56/58/285 parse, and an empty channel climbs from the start-up gain to the highest
 * gain (range 2, PGA 45: R2 0x2D) within the stock's scan readings (T-S75-IDLE), and the transmit
 * calibration (EELITE 1-3, 5, 6, 7, 15, 27) passes its check.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <board.h>
#include <siegsm/port/l1hw.h>

#include "check.h"
#include "eelite.h"
#include "l1_agc.h"
#include "l1_txpwr.h"

static uint8_t b55[56], b56[648], b58[720], b285[88];

static void put16(uint8_t *p, int v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)((unsigned)v >> 8);
}

/* A band's channel record: two points, first and last ARFCN, corrections c0 and c1. */
static void record(int band, int range, int first, int last, int c0, int c1) {
	uint8_t *r = b56 + 24 + 156 * band + 52 * range;

	put16(r, 2);
	put16(r + 4, first);
	put16(r + 6, last);
	put16(r + 28, c0);
	put16(r + 30, c1);
}

static void build(void) {
	static const int FIRST[4] = {975, 512, 512, 128}, LAST[4] = {124, 885, 810, 251};

	memset(b55, 0, sizeof(b55));
	put16(b55, 1);
	put16(b55 + 14, 3);
	for (int b = 0; b < 4; b++) {
		put16(b55 + 24 + 8 * b, -80);    /* range 0 */
		put16(b55 + 24 + 8 * b + 2, -40); /* range 1 */
		put16(b55 + 24 + 8 * b + 4, 0);   /* range 2 */
		put16(b55 + 24 + 8 * b + 6, 100 + b);
	}
	memset(b56, 0, sizeof(b56));
	for (int b = 0; b < 4; b++)
		for (int r = 0; r < 3; r++)
			record(b, r, FIRST[b], LAST[b], 0, 16);
	memset(b58, 0, sizeof(b58));
	put16(b58, 1);
	b58[12 + 64 * 4 + 10] = (uint8_t)-3;
	memset(b285, 0, sizeof(b285));
	put16(b285, 1);
	put16(b285 + 10, 810);
	put16(b285 + 12, 3);
	for (int b = 0; b < 4; b++) {
		put16(b285 + 16 + 4 * b, 300);
		put16(b285 + 18 + 4 * b, 320);
		put16(b285 + 32 + 4 * b, 600);
		put16(b285 + 34 + 4 * b, 620);
	}
}

static void sources(struct l1_agc_src src[L1_AGC_BLOCKS]) {
	src[0] = (struct l1_agc_src){b55, sizeof(b55), 16, true};
	src[1] = (struct l1_agc_src){b56, sizeof(b56), 16, true};
	src[2] = (struct l1_agc_src){b58, sizeof(b58), 16, true};
	src[3] = (struct l1_agc_src){b285, sizeof(b285), 16, true};
}

static struct l1_agc_cal cal;

static void test_layouts(void) {
	struct l1_agc_src src[L1_AGC_BLOCKS];

	build();
	sources(src);
	CHECK_INT(l1_agc_parse(src, &cal), 0);
	CHECK(cal.ok);
	CHECK_INT(cal.monitor_ref, 10);
	CHECK_INT(cal.gain_x8[10], 160 - 3);
	CHECK_INT(cal.band[1].band_offset, 101);
	CHECK_INT(cal.band[1].range_offset[0], -80);
	CHECK_INT(cal.band[2].r2_enter, 620);
	/* E-GSM 975 is the GSM900 band's first point, ARFCN 124 its last: scan indices 125 and 124 */
	CHECK_INT(cal.corr[0][125], 0);
	CHECK_INT(cal.corr[0][124], 16);
	CHECK_INT(l1_agc_position_index(L1HW_RF_GSM900, 0), 125);
	CHECK_INT(l1_agc_position_index(L1HW_RF_GSM900, 49), 0);
	CHECK_INT(l1_agc_position_index(L1HW_RF_DCS1800, 0), 174);
	CHECK_INT(l1_agc_position_index(L1HW_RF_GSM850, 123), 970);
	/* DCS: 374 positions, 0..16 linearly, rounded down: position 187 is 8 */
	CHECK_INT(cal.corr[2][174 + 187], 8);

	/* power: gain_x8[15] + corr + range 1 offset + band offset + 2 * ref - 2 * level */
	int32_t p = l1_agc_power_x8(&cal, L1HW_RF_DCS1800, 174, L1HW_RF_GAIN(1, 15), 40);
	CHECK_INT(p, 240 + 0 - 40 + 101 + 20 - 80);
	CHECK_INT(l1_agc_rxlev(p), 63);
	CHECK_INT(l1_agc_rxlev(800), 10);
	CHECK_INT(l1_agc_rxlev(0), 63);
	CHECK_INT(l1_agc_rxlev(1000), 0);

	/* a reading at the reference keeps the step; one 8 dB weaker climbs by 4 steps */
	CHECK_INT(L1HW_RF_GAIN_STEP(l1_agc_next(&cal, L1HW_RF_DCS1800, 174, L1HW_RF_GAIN(1, 15), 10)), 15);
	CHECK_INT(L1HW_RF_GAIN_STEP(l1_agc_next(&cal, L1HW_RF_DCS1800, 174, L1HW_RF_GAIN(1, 15), 10 - 32)),
	          19);
}

static void test_bad_blocks(void) {
	struct l1_agc_src src[L1_AGC_BLOCKS];

	build();
	sources(src);
	src[1].version = 15;
	CHECK_INT(l1_agc_parse(src, &cal), -EINVAL);
	CHECK(!cal.ok);
	CHECK_INT(l1_agc_block_id[cal.bad_block], 56);
	CHECK_INT(cal.gain_x8[45], 720);
	/* nominal: the range never changes, the step follows 2 dB a step (25 dB weaker: 12 steps) */
	uint16_t s = l1_agc_next(&cal, L1HW_RF_GSM900, 0, L1HW_RF_GAIN(1, 15), -100);
	CHECK_INT(L1HW_RF_GAIN_RANGE(s), 1);
	CHECK_INT(L1HW_RF_GAIN_STEP(s), 27);

	sources(src);
	src[3].found = false;
	CHECK_INT(l1_agc_parse(src, &cal), -ENOENT);
	CHECK_INT(l1_agc_block_id[cal.bad_block], 285);

	build();
	sources(src);
	record(1, 2, 513, 885, 0, 0); /* not from the band's first channel */
	CHECK_INT(l1_agc_parse(src, &cal), -EINVAL);
	CHECK_INT(l1_agc_block_id[cal.bad_block], 56);

	build();
	sources(src);
	put16(b285 + 10, 799);
	CHECK_INT(l1_agc_parse(src, &cal), -EINVAL);
}

static uint8_t apc[3][0x334], pcl[0x200], ramp[32 * 4], chan[0x798], thresh[12], amloop[28];

static void tx_sources(struct l1_agc_src src[L1_TX_BLOCKS]) {
	for (int i = 0; i < 3; i++)
		src[i] = (struct l1_agc_src){apc[i], sizeof(apc[i]), 'K', true};
	src[3] = (struct l1_agc_src){0}; /* GSM 850: absent, as on the EL71 and S75 */
	src[4] = (struct l1_agc_src){pcl, sizeof(pcl), 'K', true};
	src[5] = (struct l1_agc_src){ramp, sizeof(ramp), 'K', true};
	src[6] = (struct l1_agc_src){chan, sizeof(chan), 'K', true};
	src[7] = (struct l1_agc_src){thresh, sizeof(thresh), 'K', true};
	src[8] = (struct l1_agc_src){amloop, sizeof(amloop), 1, true};
}

static void test_tx_check(void) {
	struct l1_agc_src src[L1_TX_BLOCKS];
	unsigned int bad;

	memset(pcl, 0, sizeof(pcl));
	tx_sources(src);
	CHECK_INT(l1_tx_cal_check(src, &bad), 0);

	/* a profile beyond block 6 for DCS (band 1, PCL 5): refused; for GSM 850 (band 3): not used */
	put16(pcl + 2 * (32 + 5), 4);
	CHECK_INT(l1_tx_cal_check(src, &bad), -EINVAL);
	CHECK_INT(l1_tx_block_id[bad], 5);
	put16(pcl + 2 * (32 + 5), 3);
	put16(pcl + 2 * (96 + 5), 0x7FF);
	CHECK_INT(l1_tx_cal_check(src, &bad), 0);

	tx_sources(src);
	src[1].found = false;
	CHECK_INT(l1_tx_cal_check(src, &bad), -ENOENT);
	CHECK_INT(l1_tx_block_id[bad], 2);
	tx_sources(src);
	src[8].version = 'K';
	CHECK_INT(l1_tx_cal_check(src, &bad), -EINVAL);
	CHECK_INT(l1_tx_block_id[bad], 27);
	tx_sources(src);
	src[0].size = 0x19A; /* GMSK only, as the S68's: the stock takes it */
	CHECK_INT(l1_tx_cal_check(src, &bad), 0);
	src[0].size = 0x200;
	CHECK_INT(l1_tx_cal_check(src, &bad), -EINVAL);
	CHECK_INT(l1_tx_block_id[bad], 1);
	tx_sources(src);
	src[6].size = 0x700;
	CHECK_INT(l1_tx_cal_check(src, &bad), -EINVAL);
	CHECK_INT(l1_tx_block_id[bad], 7);
}

/* The transmit power's rules on made-up calibration (l1_txpwr.h). */
static void test_txpwr(void) {
	struct l1_agc_src src[L1_TX_BLOCKS];
	struct l1_txpwr_cal tc;
	struct l1_txpwr_ramp r;
	unsigned int bad;

	/* the band limits (gsm-l1-calibration.md fact 31) */
	CHECK_INT(l1_txpwr_pcl(L1HW_RF_GSM900, 0), 5);
	CHECK_INT(l1_txpwr_pcl(L1HW_RF_GSM900, 12), 12);
	CHECK_INT(l1_txpwr_pcl(L1HW_RF_GSM900, 31), 19);
	CHECK_INT(l1_txpwr_pcl(L1HW_RF_GSM850, 3), 5);
	CHECK_INT(l1_txpwr_pcl(L1HW_RF_DCS1800, 15), 15);
	CHECK_INT(l1_txpwr_pcl(L1HW_RF_DCS1800, 28), 15);
	CHECK_INT(l1_txpwr_pcl(L1HW_RF_DCS1800, 29), 0);
	CHECK_INT(l1_txpwr_pcl(L1HW_RF_PCS1900, 21), 15);
	CHECK_INT(l1_txpwr_pcl(L1HW_RF_PCS1900, 22), 0);
	/* one 2 dB step towards the ordered level (3GPP TS 45.008 4.7) */
	CHECK_INT(l1_txpwr_toward(L1HW_RF_GSM900, 5, 19), 6);
	CHECK_INT(l1_txpwr_toward(L1HW_RF_GSM900, 10, 2), 9);
	CHECK_INT(l1_txpwr_toward(L1HW_RF_DCS1800, 30, 3), 1);
	CHECK_INT(l1_txpwr_toward(L1HW_RF_DCS1800, 4, 4), 4);

	/* the stock's channel index (fact 34) */
	CHECK_INT(l1_txpwr_channel(L1HW_RF_GSM900, 30), 30);
	CHECK_INT(l1_txpwr_channel(L1HW_RF_GSM900, 975), 126);
	CHECK_INT(l1_txpwr_channel(L1HW_RF_GSM900, 125), L1_TXPWR_CHANNELS);
	CHECK_INT(l1_txpwr_channel(L1HW_RF_DCS1800, 512), 175);
	CHECK_INT(l1_txpwr_channel(L1HW_RF_DCS1800, 885), 548);
	CHECK_INT(l1_txpwr_channel(L1HW_RF_PCS1900, 810), 847);
	CHECK_INT(l1_txpwr_channel(L1HW_RF_GSM850, 251), 971);

	/* DAC i of band b's table = 0x100 b + i; profile n: up indices n + i, down n + 20 - i, so the
	 * top (byte 15) is n + 15 */
	memset(pcl, 0, sizeof(pcl));
	for (int b = 0; b < 3; b++)
		for (int i = 0; i < 205; i++)
			put16(apc[b] + 2 * i, (uint16_t)(0x100 * b + i));
	for (int n = 0; n < 4; n++)
		for (int i = 0; i < 16; i++) {
			ramp[32 * n + i] = (uint8_t)(n + i);
			ramp[32 * n + 16 + i] = (uint8_t)(n + 20 - i);
		}
	memset(chan, 0, sizeof(chan));
	memset(thresh, 0, sizeof(thresh));
	put16(thresh + 6, 3600); /* battery 3600-3900 mV, step 50 */
	put16(thresh + 8, 3900);
	put16(thresh + 10, 50);
	memset(amloop, 0, sizeof(amloop));
	put16(amloop + 0x0C, 0x1F);
	put16(amloop + 0x0E, 3);
	put16(amloop + 0x18, 7);
	put16(pcl + 2 * (32 + 5), 1);          /* DCS PCL 5: profile 1 */
	put16(pcl + 2 * (0 + 7), 0x4000u);     /* GSM900 PCL 7: profile 0 + the battery's state */
	put16(pcl + 2 * (0 + 9), 0xC000u);     /* GSM900 PCL 9: 3 battery + temperature */
	put16(pcl + 2 * (64 + 2), 0x1000u | 2); /* PCS PCL 2: profile 2, the channel's correction */
	tx_sources(src);
	CHECK_INT(l1_txpwr_parse(src, &tc, &bad), 0);
	CHECK(!tc.two_sets);
	CHECK_INT(tc.thresh[4], 3900);
	CHECK_INT(tc.am_loop[0][0], 0x1F);
	CHECK_INT(tc.am_loop[0][1], 3);
	CHECK_INT(tc.am_loop[3][0], 7);

	struct l1_txpwr_cond c = {0, 0, 0, false, l1_txpwr_channel(L1HW_RF_DCS1800, 512)};

	CHECK_INT(l1_txpwr_ramp(&tc, L1HW_RF_DCS1800, 5, &c, &r), 0);
	CHECK_INT(r.profile, 1);
	CHECK_INT(r.up[0], 0x100 + 1);
	CHECK_INT(r.up[15], 0x100 + 16);
	CHECK_INT(r.down[0], 0x100 + 21);
	CHECK_INT(r.down[15], 0x100 + 6);
	c.battery = 2;
	c.temp = 1;
	CHECK_INT(l1_txpwr_ramp(&tc, L1HW_RF_DCS1800, 5, &c, &r), 0);
	CHECK_INT(r.profile, 1); /* no flags: the states don't count */
	CHECK_INT(l1_txpwr_ramp(&tc, L1HW_RF_GSM900, 7, &c, &r), 0);
	CHECK_INT(r.profile, 2);
	CHECK_INT(r.up[0], 2);
	c.battery = 1;
	CHECK_INT(l1_txpwr_ramp(&tc, L1HW_RF_GSM900, 9, &c, &r), -EINVAL); /* 3 + 1: beyond block 6 */
	c.battery = 0;
	CHECK_INT(l1_txpwr_ramp(&tc, L1HW_RF_GSM900, 9, &c, &r), 0);
	CHECK_INT(r.profile, 1);
	CHECK_INT(l1_txpwr_ramp(&tc, L1HW_RF_GSM850, 5, &c, &r), -EINVAL); /* no table: no transmit */

	/* the channel's correction of the top value: PCS 550 is index 549 + 38 */
	c = (struct l1_txpwr_cond){0, 0, 0, false, l1_txpwr_channel(L1HW_RF_PCS1900, 550)};
	chan[549 + 38] = 0x3B; /* low nibble -3, high +3 */
	CHECK_INT(l1_txpwr_ramp(&tc, L1HW_RF_PCS1900, 2, &c, &r), 0);
	CHECK_INT(r.up[15], 0x200 + 17 - 3);
	CHECK_INT(r.up[14], 0x200 + 16);
	c.ant_det = true;
	CHECK_INT(l1_txpwr_ramp(&tc, L1HW_RF_PCS1900, 2, &c, &r), 0);
	CHECK_INT(r.up[15], 0x200 + 17 + 3);

	/* two sets: block 5 of 0x400 with block 7 of 0xF30; set 1's map from 0x200 */
	static uint8_t pcl2[0x400], chan2[0xF30];

	memcpy(pcl2, pcl, sizeof(pcl));
	put16(pcl2 + 0x200 + 2 * (32 + 5), 3);
	tx_sources(src);
	src[4] = (struct l1_agc_src){pcl2, sizeof(pcl2), 'K', true};
	CHECK_INT(l1_txpwr_parse(src, &tc, &bad), 0);
	CHECK(!tc.two_sets); /* block 7 of one set: set 0 only, as the stock */
	src[6] = (struct l1_agc_src){chan2, sizeof(chan2), 'K', true};
	CHECK_INT(l1_txpwr_parse(src, &tc, &bad), 0);
	CHECK(tc.two_sets);
	c = (struct l1_txpwr_cond){1, 0, 0, false, l1_txpwr_channel(L1HW_RF_DCS1800, 512)};
	CHECK_INT(l1_txpwr_ramp(&tc, L1HW_RF_DCS1800, 5, &c, &r), 0);
	CHECK_INT(r.profile, 3);

	/* the battery monitor (fact 33): 3600-3900 step 50, so base 3300, width 300 */
	const uint16_t thr[3] = {3600, 3900, 50};
	const uint16_t bad_thr[3] = {3900, 3600, 50};

	CHECK_INT(l1_txpwr_monitor(0, 3200, thr), 0);
	CHECK_INT(l1_txpwr_monitor(0, 3700, thr), 1); /* above 3650: (3700 - 3300 + 49) / 300 */
	CHECK_INT(l1_txpwr_monitor(0, 4200, thr), 3); /* unclamped... */
	CHECK_INT(L1_TXPWR_STATE(3), 2);             /* ...the ramp takes 2 */
	CHECK_INT(l1_txpwr_monitor(1, 3600, thr), 1); /* within the hysteresis */
	CHECK_INT(l1_txpwr_monitor(1, 3500, thr), 0); /* below 3550: (3500 - 3300 + 50) / 300 */
	CHECK_INT(l1_txpwr_monitor(1, 3000, bad_thr), 1);
}

static void test_fullflash(void) {
	const char *path = getenv(FULLFLASH_VAR);

	if (!path || !*path) {
		printf("test_l1_agc: %s not set, the phone's own blocks skipped\n", FULLFLASH_VAR);
		return;
	}
	for (size_t i = 0; i < fw89_board()->region_count; i++) {
		const struct fw89_board_region *r = &fw89_board()->regions[i];
		struct l1_agc_src src[L1_AGC_BLOCKS];

		if (strcmp(r->name, "EELITE") != 0)
			continue;
		uint8_t *region = malloc(r->size);
		FILE *f = fopen(path, "rb");

		CHECK(region && f);
		if (!region || !f)
			return;
		fseek(f, (long)(r->start - 0xA0000000u), SEEK_SET);
		CHECK_INT(fread(region, 1, r->size, f), r->size);
		fclose(f);
		for (unsigned int b = 0; b < L1_AGC_BLOCKS; b++) {
			struct eelite_block e;

			src[b] = (struct l1_agc_src){0};
			if (eelite_find(region, r->size, l1_agc_block_id[b], &e) == 0)
				src[b] = (struct l1_agc_src){e.data, e.size, e.version, true};
		}
		CHECK_INT(l1_agc_parse(src, &cal), 0);

		struct l1_agc_src tx[L1_TX_BLOCKS];
		static uint8_t inl[L1_TX_BLOCKS][L1HW_CAL_INLINE_MAX];
		unsigned int bad;

		for (unsigned int b = 0; b < L1_TX_BLOCKS; b++) {
			struct eelite_block e;

			tx[b] = (struct l1_agc_src){0};
			if (eelite_find(region, r->size, l1_tx_block_id[b], &e) != 0)
				continue;
			const uint8_t *d = e.data;
			if (d == e.inline_data) {
				memcpy(inl[b], e.inline_data, sizeof(inl[b]));
				d = inl[b];
			}
			tx[b] = (struct l1_agc_src){d, e.size, e.version, true};
		}
		CHECK_INT(l1_tx_cal_check(tx, &bad), 0);

		/* every level of every band with a table gives a ramp in every state and set (values
		 * read here only, never kept: they are the phone's) */
		struct l1_txpwr_cal tc;

		CHECK_INT(l1_txpwr_parse(tx, &tc, &bad), 0);
		for (uint8_t band = 0; band < 3; band++)
			for (uint8_t p = 0; p < 32; p++)
				for (unsigned int k = 0; k < 36u; k++) {
					struct l1_txpwr_cond c = {(uint8_t)(tc.two_sets ? k / 18u : 0u), (uint8_t)(k % 3u),
					                          (uint8_t)(k / 3u % 3u), k / 9u % 2u != 0,
					                          l1_txpwr_channel(band, band == 0 ? 1 : 600)};
					struct l1_txpwr_ramp rr;

					CHECK_INT(l1_txpwr_ramp(&tc, band, l1_txpwr_pcl(band, p), &c, &rr), 0);
				}

		/* an empty channel (level 0) from the start-up gain: the highest gain within four
		 * readings, as the stock's scan reaches R2 0x2D */
		uint16_t s = L1HW_RF_GAIN(1, 15);
		for (int n = 0; n < 4; n++)
			s = l1_agc_next(&cal, L1HW_RF_DCS1800, 174 + 100, s, 0);
		CHECK_INT(L1HW_RF_GAIN_RANGE(s), 2);
		CHECK_INT(L1HW_RF_GAIN_STEP(s), 45);
		free(region);
		return;
	}
	CHECK(0);
}

int main(void) {
	test_layouts();
	test_bad_blocks();
	test_tx_check();
	test_txpwr();
	test_fullflash();
	return check_result("test_l1_agc");
}
