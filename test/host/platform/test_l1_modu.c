/* SPDX-License-Identifier: MIT */
/*
 * platform/gsm-l1's MODU_INIT from the phone's EEPROM (l1_modu_cal.c, doc/hw/gsm-l1-calibration.md
 * "The modulator"): the block's checks and the stock's word selection (dsp_modu_init A0A74CAC)
 * on a block built here; with FW89_FULLFLASH_<BOARD> set (read only), the phone's own EELITE 65
 * is found and parsed. No phone's values are kept here.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <board.h>

#include "check.h"
#include "eelite.h"
#include "l1_agc.h"
#include "l1_modu_cal.h"

static void put16(uint8_t *p, int v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)((unsigned)v >> 8);
}

static void test_synthetic(void) {
	/* a pair a band, each unlike its neighbours, so that a wrong word shows */
	static const int w[12] = {-1, -300, -5, -25, -15, 20, 7, -9, 220, 221, 3, 8};
	uint8_t b[L1_MODU_SIZE];
	uint16_t params[L1_MODU_WORDS];

	for (unsigned int i = 0; i < 12u; i++)
		put16(b + 2u * i, w[i]);
	struct l1_agc_src src = {b, sizeof(b), 6, true};

	CHECK_INT(l1_modu_check(&src), 0);
	src.found = false;
	CHECK_INT(l1_modu_check(&src), -ENOENT);
	src.found = true;
	src.version = 5;
	CHECK_INT(l1_modu_check(&src), -EINVAL);
	src.version = 6;
	src.size = 22;
	CHECK_INT(l1_modu_check(&src), -EINVAL);

	for (unsigned int band = 0; band < 6u; band++) {
		unsigned int pair = band < 3u ? band + 1u : 0u; /* w[2..3] is band 0's pair, w[0..1] the default */

		l1_modu_params(b, band, false, params);
		CHECK_INT((int16_t)params[0], w[2u * pair]);
		CHECK_INT((int16_t)params[1], w[2u * pair + 1u]);
		CHECK_INT(params[2], 220);
		CHECK_INT(params[3], 221);
		CHECK_INT(params[4], 3);
		CHECK_INT(params[5], 21);
		CHECK_INT(params[6], 0);
		CHECK_INT(params[7], 8);
		CHECK_INT(params[8], 8);
		l1_modu_params(b, band, true, params);
		CHECK_INT(params[6], 1);
		CHECK_INT((int16_t)params[0], w[2u * pair]);
	}
	/* signed offsets keep their sign through the negative range */
	put16(b + 4, -32768);
	put16(b + 6, 32767);
	l1_modu_params(b, 0u, true, params);
	CHECK_INT((int16_t)params[0], -32768);
	CHECK_INT((int16_t)params[1], 32767);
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
		printf("test_l1_modu: %s not set, the phone's own block skipped\n", FULLFLASH_VAR);
		return;
	}
	uint32_t lite_size = 0;
	uint8_t *lite = read_region(path, "EELITE", &lite_size);

	if (!lite)
		return;
	struct eelite_block e;

	CHECK_INT(eelite_find(lite, lite_size, L1_MODU_BLOCK_ID, &e), 0);
	CHECK_INT(e.version, L1_MODU_VERSION);
	CHECK_INT(e.size, L1_MODU_SIZE);
	CHECK(e.data != e.inline_data);
	struct l1_agc_src src = {e.data, e.size, e.version, true};

	CHECK_INT(l1_modu_check(&src), 0);
	uint16_t params[L1_MODU_WORDS];

	l1_modu_params(e.data, 0u, true, params);
	CHECK(params[2] > 0 && params[2] <= 0x7FFF); /* the amplitudes: positive */
	CHECK_INT(params[3], params[2]);            /* IAMP = QAMP */
	CHECK_INT(e.data[20] | e.data[21] << 8, 0); /* GMSK_FREQ 0 */
	free(lite);
}

int main(void) {
	test_synthetic();
	test_fullflash();
	return check_result("test_l1_modu");
}
