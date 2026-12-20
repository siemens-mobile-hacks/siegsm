/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <string.h>

#include <siegsm/cbch.h>
#include "cbch.h"

static struct siegsm_cbch_page out;
static uint8_t si4[23] = {
	[0] = 0x41, [1] = 6, [2] = 0x1c, [13] = 0x64,
	[14] = 0x30, [15] = 0xa2, [16] = 0,
};

static void page(uint8_t number, uint16_t topic, uint8_t dcs, uint8_t serial, char ch) {
	uint8_t block[23] = {0x30, 0x12, serial, topic >> 8, topic, dcs, number};
	for (unsigned i = 7; i < 23; i += 2)
		block[i + 1] = i == 7 ? ch : '\r';
	cbch_block(32, true, block);
}

static void config(void) {
	uint8_t tsc = 0;
	struct siegsm_cbch_filter filters[] = {
		{.first = 50, .last = 59, .languages = SIEGSM_CBCH_ALL_LANGUAGES},
		{.first = 61, .last = 62, .languages = 2},
	};
	assert(!cbch_si4(si4, 512, &tsc));
	assert(siegsm_cbch_subscribe(NULL, 1) == -EINVAL);
	assert(siegsm_cbch_subscribe(filters, 9) == -EINVAL);
	assert(!siegsm_cbch_subscribe(filters, 2));
	struct siegsm_cbch_filter active[2];
	assert(siegsm_cbch_filters(active, 1) == -ENOSPC);
	assert(siegsm_cbch_filters(active, 2) == 2);
	assert(active[0].last == 59 && active[1].first == 61 && active[1].languages == 2);
	assert(!cbch_si4(si4, 513, &tsc));
	si4[0] = 0x31;
	assert(!cbch_si4(si4, 512, &tsc));
	si4[0] = 0x41;
	si4[15] |= 0x10;
	assert(!cbch_si4(si4, 512, &tsc));
	si4[15] &= ~0x10;
	si4[14]++;
	assert(!cbch_si4(si4, 512, &tsc));
	for (unsigned int tn = 0; tn < 8; tn++) {
		si4[14] = 0x50 | tn;
		assert(cbch_si4(si4, 512, &tsc) == (tn >= 1 && tn <= 3));
	}
	si4[14] = 0x30;
	assert(cbch_si4(si4, 512, &tsc) && tsc == 5);
}

static void pages(void) {
	uint8_t tsc;
	page(0x10, 50, 0x48, 0, 'X');
	page(0x01, 50, 0x48, 0, 'X');
	page(0x21, 50, 0x48, 0, 'X');
	page(0x11, 49, 0x48, 0, 'X');
	page(0x11, 60, 0x48, 0, 'X');
	page(0x11, 61, 0x48, 0, 'X');
	page(0x11, 51, 0x44, 0, 'X');
	assert(siegsm_cbch_read(1, &out) == -ENOENT);
	for (int p = 15; p > 0; p--) {
		page(p * 16 + 15, 59, 0x48, 3, 'A' + p - 1);
		assert(cbch_si4(si4, 512, &tsc));
		if (p > 1)
			assert(siegsm_cbch_read(1, &out) == -ENOENT);
	}
	page(0x1f, 59, 0x48, 3, 'X');
	for (unsigned i = 1; i <= 15; i++) {
		assert(!siegsm_cbch_read(i, &out));
		assert(out.pages == 15 && out.page == i && out.id == 59 && out.serial == 0x1203);
		assert(out.text[0] == (int)('A' + i - 1) && !out.text[1]);
	}
	assert(siegsm_cbch_read(16, &out) == -ENOENT);
	assert(siegsm_cbch_read(0, &out) == -EINVAL);
	page(0x12, 50, 0x48, 4, 'A');
	page(0x22, 50, 0x48, 5, 'B');
	assert(!siegsm_cbch_read(1, &out) && out.id == 59);
	page(0x12, 50, 0x48, 5, 'C');
	assert(!siegsm_cbch_read(1, &out) && out.id == 50 && !strcmp(out.text, "C"));
	uint8_t si3[23] = {0x49, 6, 0x1b, 0, 1, 0, 0xf1, 0x10, 0, 1};
	cbch_si3(si3);
	page(0x12, 50, 0x48, 6, 'D');
	cbch_resync();
	assert(!siegsm_cbch_read(1, &out) && !strcmp(out.text, "C"));
	cbch_si3(si3);
	assert(cbch_si4(si4, 512, &tsc));
	page(0x22, 50, 0x48, 6, 'E');
	assert(!siegsm_cbch_read(1, &out) && !strcmp(out.text, "C"));
	si3[4]++;
	cbch_si3(si3);
	assert(siegsm_cbch_read(1, &out) == -ENOENT);
	page(0x11, 50, 0x48, 7, 'F');
	page(0x11, 51, 0x48, 8, 'G');
	page(0x11, 50, 0x48, 7, 'F');
	assert(!siegsm_cbch_read(1, &out) && out.id == 51);
	si3[4]++;
	cbch_si3(si3);
	page(0x11, 50, 0x48, 7, 'F');
	assert(!siegsm_cbch_read(1, &out));
	cbch_reset();
	assert(siegsm_cbch_read(1, &out) == -ENOENT);
}

static void language(void) {
	uint8_t b[23] = {0x30, 0, 1, 0, 62, 0x10, 0x11};
	struct siegsm_sms_data text;
	uint8_t tsc;

	assert(cbch_si4(si4, 512, &tsc));
	assert(!siegsm_sms_encode("de\rTest\r\r\r\r\r\r\r\r\r\r\r", &text));
	memcpy(b + 7, text.data, 16);
	cbch_block(32, true, b);
	assert(siegsm_cbch_read(1, &out) == -ENOENT);
	assert(!siegsm_sms_encode("en\rTest\r\r\r\r\r\r\r\r\r\r\r", &text));
	memcpy(b + 7, text.data, 16);
	b[9] ^= 1;
	cbch_block(32, true, b);
	assert(siegsm_cbch_read(1, &out) == -ENOENT);
	b[9] ^= 1;
	cbch_block(32, true, b);
	assert(!siegsm_cbch_read(1, &out) && !strcmp(out.text, "Test"));
	b[5] = 0x11;
	b[8] &= 0x3f;
	for (unsigned i = 9; i < 23; i += 2) {
		b[i] = 0;
		b[i + 1] = i == 9 ? 'Z' : '\r';
	}
	cbch_block(32, true, b);
	assert(!siegsm_cbch_read(1, &out) && !strcmp(out.text, "Z"));
	cbch_reset();
}

static void blocks(void) {
	char text[94];
	memset(text, '\r', 93);
	memcpy(text, "A test", 6);
	text[93] = 0;
	struct siegsm_sms_data data;
	assert(!siegsm_sms_encode(text, &data));
	uint8_t raw[88] = {0x01, 0x23, 0, 62, 1, 0x11};
	memcpy(raw + 6, data.data, 82);
	uint8_t block[4][23];
	for (unsigned i = 0; i < 4; i++) {
		block[i][0] = i == 3 ? 0x33 : (0x20 | i);
		memcpy(block[i] + 1, raw + 22 * i, 22);
	}
	uint8_t tsc;
	assert(cbch_si4(si4, 512, &tsc));
	for (unsigned test = 0; test < 9; test++) {
		for (unsigned i = 0; i < 4; i++) {
			if (test == 1 && i == 1)
				continue;
			uint32_t fn = 32 + 51 * i;
			uint8_t b[23];
			memcpy(b, block[i], 23);
			if (test == 2 && i > 0)
				fn += 408;
			if (test == 3)
				fn += 51;
			if (test == 4)
				b[0] ^= 0x40;
			if (test == 5 && i == 0)
				b[0] = 0x28;
			if (test == 6 && i == 2)
				b[0] = 0x2f;
			if (test == 7 && i == 0)
				b[5] = 0;
			bool more = cbch_block(fn, test || i != 2, b) == CBCH_MORE;
			if (test == 8)
				assert(more == (i < 3));
			if ((!test && i == 2) || (test == 6 && i == 2) || (test == 7 && !i))
				assert(!more);
		}
		if (test < 8)
			assert(siegsm_cbch_read(1, &out) == -ENOENT);
	}
	assert(!siegsm_cbch_read(1, &out) && !strcmp(out.text, "A test"));
	assert(!cbch_block(440, true, block[0])); /* repeated page */
	assert(!cbch_block(848, true, (uint8_t[23]){0x2f}));
	uint8_t filtered[23] = {0x20, 0x01, 0x24, 0, 40, 1, 0x1f};
	assert(cbch_block(848, true, filtered) == 14);
	filtered[6] = 0x35;
	assert(cbch_block(848, true, filtered) == 2);
	assert(cbch_block(848, false, filtered) == 0);
	filtered[0] = 0x28; /* schedule message */
	assert(cbch_block(848, true, filtered) == 0);
	filtered[0] = 0x20;
	filtered[6] = 0x05;
	assert(cbch_block(848, true, filtered) == 0);
	assert(out.serial == 0x123 && out.page == 1 && out.pages == 1);
	struct siegsm_cbch_filter f = {.first = 62, .last = 62, .invert = true,
	        .languages = SIEGSM_CBCH_ALL_LANGUAGES};
	assert(!siegsm_cbch_subscribe(&f, 1));
	assert(cbch_si4(si4, 512, &tsc));
	page(0x11, 62, 0x48, 6, 'X');
	assert(siegsm_cbch_read(1, &out) == -ENOENT);
	page(0x11, 63, 0x48, 6, 'A');
	assert(!siegsm_cbch_read(1, &out) && out.id == 63);
	assert(!siegsm_cbch_subscribe(NULL, 0));
	assert(!cbch_si4(si4, 512, &tsc));
	assert(siegsm_cbch_read(1, &out) == -ENOENT);
}

int main(void) {
	config();
	pages();
	language();
	blocks();
	return 0;
}
