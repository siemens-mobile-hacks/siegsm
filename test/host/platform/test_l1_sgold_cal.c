/* SPDX-License-Identifier: MIT */
/*
 * The SGOLD's calibration and crystal loop (FW89's doc/hw/gsm-l1-sgold.md, "The crystal", "Receive
 * gain", "Transmit power") on blocks built here: the parts of the two transceivers in one block, the
 * blocks each refuses, a gain's next state by hand, and the loop's schedules and gains.
 */
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "l1_afc.h"
#include "l1_agc.h"
#include "l1_txpwr.h"

static enum l1hw_rf_chip chip;

enum l1hw_rf_chip l1hw_rf_chip(void) {
	return chip;
}

static void put16(uint8_t *p, int v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)((unsigned int)v >> 8);
}

static void words(uint8_t *p, const int16_t *v, unsigned int n) {
	for (unsigned int i = 0; i < n; i++)
		put16(p + 2 * i, v[i]);
}

#define CHANNEL_ENTRIES 6u
static uint8_t b55[24], numbers[8 * CHANNEL_ENTRIES], values[8 * CHANNEL_ENTRIES], slopes[8 * CHANNEL_ENTRIES];
static uint8_t b58[2 * L1_AGC_ROW * L1_AGC_ROWS], b285[82];
static struct l1_agc_src rx[L1_AGC_BLOCKS];

/* Two transceivers' parts, the Hitachi chip's first; a corrected channel is value / 4 in 1/8 dB. */
static void build_rx(void) {
	static const int16_t OFFSETS[12] = {5, 6, 7, 8, -35, -34, -33, -32, 3, 4, 5, 6};
	/* A segment's last channel, and the band's last alone: P-GSM, DCS, PCS. */
	static const int16_t LAST[CHANNEL_ENTRIES] = {0xE0, 0xE0, 0x432, 0x432, 0x577, 0};
	static const int16_t B285[41] = {2, 4, 5, 15, 41,
	        L1_AGC_STEPPED, 0, 200, 200, 200, 200, 220, 220, 220, 220,
	        L1_AGC_RANGED, 0, 416, 416, 416, 416, 440, 440, 440, 440, 736, 736, 736, 736, 760, 760, 760, 760,
	        0, 0, 0, 0, 0, 0, 0, 0};

	words(b55, OFFSETS, 12);
	for (unsigned int half = 0; half < 4u; half++) {
		words(numbers + 2u * CHANNEL_ENTRIES * half, LAST, CHANNEL_ENTRIES);
		for (unsigned int e = 0; e < CHANNEL_ENTRIES; e++)
			put16(values + 2u * (CHANNEL_ENTRIES * half + e), half < 2u ? 40 : 80);
	}
	memset(slopes, 0, sizeof(slopes));
	memset(b58, 0, sizeof(b58));
	words(b285, B285, 41);
	rx[L1_AGC_B55] = (struct l1_agc_src){b55, sizeof(b55), 12, true};
	rx[L1_AGC_B56] = (struct l1_agc_src){numbers, sizeof(numbers), 14, true};
	rx[L1_AGC_B57] = (struct l1_agc_src){values, sizeof(values), 0, true};
	rx[L1_AGC_B58] = (struct l1_agc_src){b58, sizeof(b58), 0, true};
	rx[L1_AGC_B144] = (struct l1_agc_src){slopes, sizeof(slopes), 0, true};
	rx[L1_AGC_B285] = (struct l1_agc_src){b285, sizeof(b285), 0, true};
}

#define GAIN(range, step) (uint16_t)((range) << 7 | (step))

static void test_receive(void) {
	struct l1_agc_cal cal;
	unsigned int ch = l1_agc_position_index(L1HW_RF_GSM900, 50); /* ARFCN 1 */

	build_rx();
	chip = L1HW_RF_HD155155;
	assert(l1_agc_parse(rx, &cal) == 0 && cal.ok && cal.type == L1_AGC_STEPPED && !cal.whole_mean);
	assert(cal.corr[0][ch] == 10 && cal.corr[1][ch] == 10);
	/* 16 * 20 + 5 + 10 + 3 + 2 * 225 - 2 * 225 */
	assert(l1_agc_power_x8(&cal, L1HW_RF_GSM900, ch, GAIN(1, 20), 225) == 338);
	assert(l1_agc_next(&cal, L1HW_RF_GSM900, ch, GAIN(1, 20), 225) == GAIN(1, 20));
	/* 80 quarter dB above the reference: 20 dB, and the amplifier goes off, 5 dB of its own. */
	assert(l1_agc_next(&cal, L1HW_RF_GSM900, ch, GAIN(1, 20), 305) == (0xC000 | GAIN(0, 13)));

	/* A row of block 58: 25 degrees C is the fourth, the lowest and highest hold beyond. */
	b58[3 * L1_AGC_ROW + 20] = 8;
	b58[(L1_AGC_ROWS - 1) * L1_AGC_ROW + 20] = 16;
	l1_agc_temperature_dk(&cal, 2980);
	assert(l1_agc_power_x8(&cal, L1HW_RF_GSM900, ch, GAIN(1, 20), 225) == 346);
	l1_agc_temperature_dk(&cal, 4000);
	assert(l1_agc_power_x8(&cal, L1HW_RF_GSM900, ch, GAIN(1, 20), 225) == 354);
	l1_agc_temperature_dk(&cal, 2000);
	assert(l1_agc_power_x8(&cal, L1HW_RF_GSM900, ch, GAIN(1, 20), 225) == 338);

	chip = L1HW_RF_HD155165;
	assert(l1_agc_parse(rx, &cal) == 0 && cal.type == L1_AGC_STEPPED && cal.whole_mean);

	chip = L1HW_RF_PMB6270;
	assert(l1_agc_parse(rx, &cal) == 0 && cal.type == L1_AGC_RANGED && cal.corr[1][ch] == 20);
	/* 8 * (10 - 6) + 5 + 20 + 3, and half the level's word off. */
	assert(l1_agc_power_x8(&cal, L1HW_RF_GSM900, ch, GAIN(1, 10), 0) == 60);
	/* The step takes the calibration's 52 out: 6 steps of 1 dB. A strong cell has neither amplifier. */
	assert(l1_agc_next(&cal, L1HW_RF_GSM900, ch, GAIN(1, 10), 0) == GAIN(0, 4));
	assert(l1_agc_next(&cal, L1HW_RF_GSM900, ch, GAIN(1, 6), -210) == (GAIN(1, 4)));
	assert(l1_agc_next(&cal, L1HW_RF_GSM900, ch, GAIN(1, 6), -380) == (GAIN(1, 4) | 0x40));
}

static void test_receive_refused(void) {
	struct l1_agc_cal cal;

	chip = L1HW_RF_PMB6270;
	for (unsigned int b = 0; b < L1_AGC_BLOCKS; b++) {
		build_rx();
		rx[b].found = false;
		assert(l1_agc_parse(rx, &cal) == -ENOENT && !cal.ok && cal.bad_block == b);
		assert(cal.type == L1_AGC_RANGED);
		build_rx();
		rx[b].size -= 2;
		assert(l1_agc_parse(rx, &cal) == -EINVAL && cal.bad_block == b);
	}
	/* An American phone's low band. */
	build_rx();
	for (unsigned int half = 0; half < 4u; half++) {
		put16(numbers + 2 * CHANNEL_ENTRIES * half, 0x5F4);
		put16(numbers + 2 * CHANNEL_ENTRIES * half + 2, 0x5F4);
	}
	assert(l1_agc_parse(rx, &cal) == 0);
	assert(cal.corr[1][l1_agc_position_index(L1HW_RF_GSM850, 0)] == 20);
	assert(cal.corr[1][l1_agc_position_index(L1HW_RF_GSM900, 50)] == 0);
	/* No DCS 1800, a segment that ends beyond its band, the other chip's part. */
	build_rx();
	put16(numbers + 4 * CHANNEL_ENTRIES + 4, 0xE0);
	put16(numbers + 4 * CHANNEL_ENTRIES + 6, 0xE0);
	assert(l1_agc_parse(rx, &cal) == -EINVAL && cal.bad_block == L1_AGC_B56);
	build_rx();
	put16(numbers + 4 * CHANNEL_ENTRIES + 2, 0x100);
	assert(l1_agc_parse(rx, &cal) == -EINVAL && cal.bad_block == L1_AGC_B56);
	build_rx();
	put16(b285 + 2 * 15, L1_AGC_STEPPED);
	assert(l1_agc_parse(rx, &cal) == -EINVAL && cal.bad_block == L1_AGC_B285);
}

static void test_transmit(void) {
	static uint8_t apc[2 * 174], map[2][0x100], ramps[2][3 * L1_TXPWR_PROFILE_BYTES], chan[2 * L1_TXPWR_CHANNELS];
	struct l1_agc_src src[L1_TX_BLOCKS] = {
	        [0] = {apc, sizeof(apc), 1, true},
	        [4] = {map[0], sizeof(map[0]), 0, true},
	        [5] = {ramps[0], sizeof(ramps[0]), 0, true},
	        [6] = {map[1], sizeof(map[1]), 1, true},
	        [7] = {ramps[1], sizeof(ramps[1]) - L1_TXPWR_PROFILE_BYTES, 1, true},
	        [8] = {chan, sizeof(chan), 0, true},
	};
	struct l1_txpwr_cal cal;
	unsigned int bad;

	for (unsigned int i = 0; i < sizeof(map[0]); i += 2)
		put16(map[0] + i, 2); /* the third ramp, which only the Hitachi chip has here */
	chip = L1HW_RF_HD155155;
	assert(l1_txpwr_parse(src, &cal, &bad) == 0 && cal.ok);
	assert(cal.apc[0] == apc && !cal.apc[1] && !cal.apc[2] && !cal.apc[3]);
	assert(cal.temp_states == 3u && cal.thresh[0] == 2830 && cal.chan == chan && cal.profiles == 3u);
	chip = L1HW_RF_PMB6270;
	assert(l1_txpwr_parse(src, &cal, &bad) == 0);
	assert(cal.temp_states == 4u && cal.thresh[0] == 2580 && cal.chan == chan + L1_TXPWR_CHANNELS);
	assert(cal.prof == ramps[1] && cal.profiles == 2u);
	/* The channel's correction, two steps down here, moves both ramps' highest level. */
	struct l1_txpwr_ramp out;
	struct l1_txpwr_cond cond = {.channel = 7};
	for (unsigned int i = 0; i < sizeof(apc); i += 2)
		put16(apc + i, (uint16_t)(i / 2u));
	put16(map[1] + 2 * l1_txpwr_pcl(0, 5), 0x1000);
	memset(ramps[1], 100, L1_TXPWR_PROFILE_BYTES);
	chan[L1_TXPWR_CHANNELS + 7] = 0x0A;
	assert(l1_txpwr_ramp(&cal, 0, l1_txpwr_pcl(0, 5), &cond, &out) == 0);
	assert(out.up[14] == 100 && out.up[15] == 98 && out.down[0] == 98 && out.down[1] == 100);
	cond.channel = 8;
	assert(l1_txpwr_ramp(&cal, 0, l1_txpwr_pcl(0, 5), &cond, &out) == 0);
	assert(out.up[15] == 100 && out.down[0] == 100);
	/* Nothing transmits without a power table, a ramp the block has, or the blocks. */
	put16(map[1] + 2 * l1_txpwr_pcl(0, 5), 2);
	assert(l1_txpwr_parse(src, &cal, &bad) == -EINVAL && bad == 6u && !cal.ok);
	put16(map[1] + 2 * l1_txpwr_pcl(0, 5), 0);
	src[0].found = false;
	assert(l1_txpwr_parse(src, &cal, &bad) == -ENOENT && bad == 0u && !cal.ok);
	src[0] = (struct l1_agc_src){apc, sizeof(apc) - 2, 1, true};
	assert(l1_txpwr_parse(src, &cal, &bad) == -EINVAL && bad == 0u && !cal.ok);
	src[0].size += 2;
	for (unsigned int b = 6; b < 9u; b++) {
		src[b].found = false;
		assert(l1_txpwr_parse(src, &cal, &bad) == -ENOENT && bad == b && !cal.ok);
		src[b].found = true;
	}
}

static void test_model(void) {
	uint8_t block[L1_AFC_MODEL_SIZE] = {0};
	struct l1_afc_cal cal;

	put16(block, 0x8000);
	put16(block + 2, 0x8000);
	block[7] = 0x40;
	put16(block + 0x1A, 1000);
	assert(l1_afc_parse(block, sizeof(block), 0, &cal) == L1_AFC_OK);
	/* 139 quarter steps below: (139^3 * 32 / 85 + 2000) * 256. */
	assert(l1_afc_model(&cal, 2467) == 1013056 * 256);
	assert(l1_afc_value(&cal, 1013056 * 256) == 15828 / 2);
	assert(l1_afc_value(&cal, -5) == 0);
	/* The slope's change moves what lies above the break point, and the DAC's top holds. */
	put16(block + 2, 0x4000);
	assert(l1_afc_parse(block, sizeof(block), 0, &cal) == L1_AFC_OK);
	assert(l1_afc_value(&cal, 0x4000 * 0x4000 + 0x2000 * 100) == (0x4000 + 100) / 2);
	assert(l1_afc_value(&cal, INT32_MAX) <= 0x7FFF);

	assert(l1_afc_parse(block, sizeof(block), 1, &cal) == L1_AFC_BAD_MODEL);
	assert(l1_afc_parse(block, sizeof(block) - 1, 0, &cal) == L1_AFC_BAD_MODEL);
	put16(block, 0x1000);
	assert(l1_afc_parse(block, sizeof(block), 0, &cal) == L1_AFC_BAD_MODEL);
}

static void interval(struct l1_afc_track *t, int16_t word, unsigned int bursts, uint16_t quality) {
	for (unsigned int i = 0; i < bursts; i++)
		l1_afc_track_burst(t, word, quality, 0);
	l1_afc_track_update(t, 102, 102);
}

/* The crystal on a phone: a correction that is off by x k / 2 gives the word x (the stock's search,
 * A13432AC). The emulator has no such feedback. */
static const int16_t SEARCH_K[4] = {30212, 15536, 14604, 32455};

static int16_t word_of(const struct l1_afc_track *t, int64_t right, unsigned int band) {
	return (int16_t)((right - t->f) * 2 / SEARCH_K[band]);
}

static void test_track_closed(void) {
	static const struct {
		uint8_t state, n;
		int16_t frames, words;
	} MODES[] = {{L1_AFC_TRACK_IDLE, 2, 102, 4}, {L1_AFC_TRACK_IDLE, 9, 459, 4},
		{L1_AFC_TRACK_ACCESS, 5, 51, 4}, {L1_AFC_TRACK_DEDICATED, 5, 51, 8},
		{L1_AFC_TRACK_TRAFFIC, 5, 52, 48}, {L1_AFC_TRACK_PACKET, 5, 52, 40}};
	unsigned int seed = 1;

	for (unsigned int band = 0; band < 4; band++) {
		struct l1_afc_track t;
		int64_t right = 800000000;

		l1_afc_track_init(&t);
		l1_afc_track_search(&t, (uint8_t)band, (int32_t)right - 300 * (SEARCH_K[band] / 2));
		assert(word_of(&t, right, band) >= 299);
		l1_afc_track_sync(&t, word_of(&t, right, band));
		assert(abs(word_of(&t, right, band)) <= 2);
		for (unsigned int round = 0; round < 12; round++) {
			unsigned int m = round % (sizeof(MODES) / sizeof(MODES[0]));

			l1_afc_track_enter(&t, MODES[m].state, (uint8_t)band, MODES[m].n);
			for (int update = 0; update < 400; update++) {
				/* It warms up in one round and cools down in the next, by a word every two seconds. */
				right += (int64_t)(round & 1 ? -1 : 1) * MODES[m].frames * SEARCH_K[band] / 867;
				for (int i = 0; i < MODES[m].words; i++) {
					seed = seed * 1103515245u + 12345u;
					l1_afc_track_burst(&t, (int16_t)(word_of(&t, right, band) + (int)(seed >> 16) % 21 - 10),
					        0x300, 0);
				}
				int16_t k = MODES[m].frames;
				l1_afc_track_update(&t, MODES[m].state == L1_AFC_TRACK_IDLE ? (int16_t)(k - 3) : k, k);
				assert(abs(word_of(&t, right, band)) <= 15);
			}
		}
	}
}

static void test_track(void) {
	struct l1_afc_track t;
	int32_t f = 1000000;

	l1_afc_track_init(&t);
	l1_afc_track_search(&t, 1, f);
	l1_afc_track_sync(&t, 10);
	assert(t.f == (f += 10 * 15536 / 2));
	l1_afc_track_enter(&t, L1_AFC_TRACK_IDLE, 1, 2);
	interval(&t, 20, 4, 0x200);
	assert(t.f == (f += 20 * 0x282E / 2) && t.samples == 4 && t.integral == 0);
	interval(&t, 20, 4, 0x200);
	assert(t.f == (f += 20 * 0x282E / 2));
	/* The first step's two updates are over: the last one's gains, an integral too. */
	interval(&t, 20, 4, 0x200);
	assert(t.index == 6 && t.integral == 20 * 0x02EA / 102);
	assert(t.f == (f += (20 * 0x1417 + 102 * t.integral) / 2));
	/* After three updates a search goes on from the correction, not from the model. */
	l1_afc_track_search(&t, 1, 5);
	assert(t.f == f && t.credit == 2);
	l1_afc_track_search(&t, 1, 5);
	assert(t.f == 5);

	/* A word beyond the stock's limit counts as the limit. */
	l1_afc_track_enter(&t, L1_AFC_TRACK_DEDICATED, 0, 2);
	interval(&t, 3000, 1, 0x200);
	assert(t.x == 2000);
	/* Traffic without a good word leaves the correction. */
	l1_afc_track_enter(&t, L1_AFC_TRACK_TRAFFIC, 0, 2);
	interval(&t, 20, 8, 0x200);
	f = t.f;
	interval(&t, 500, 8, 0x100);
	assert(t.f == f && t.bad);
	interval(&t, 20, 8, 0x200);
	/* 40 more than the last one is no jump, 100 is: back to the first step. */
	interval(&t, 60, 8, 0x200);
	assert(t.index != t.first || t.left != 1);

	assert(l1_afc_word_fresh(0x0010, 0x100) && !l1_afc_word_fresh(l1_afc_word_taken(0x0010), 0x100));
	assert(l1_afc_word_fresh(0xFFF0, 0x100) && !l1_afc_word_fresh(l1_afc_word_taken(0xFFF0), 0x100));
	assert(!l1_afc_word_fresh(0x0010, 0x96B) && l1_afc_word_fresh(0x0010, 0xFF80));
}

int main(void) {
	test_receive();
	test_receive_refused();
	test_transmit();
	test_model();
	test_track();
	test_track_closed();
	return 0;
}
