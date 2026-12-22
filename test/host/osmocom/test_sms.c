/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <string.h>

#include <siegsm/sms.h>

static void roundtrip(const char *s, unsigned dcs, unsigned length) {
	struct siegsm_sms_data data;
	char text[SIEGSM_SMS_TEXT];
	assert(siegsm_sms_encode(s, &data) == 0);
	assert(data.dcs == dcs && data.udl == length);
	unsigned bytes = dcs ? length : (7 * length + 7) / 8;
	assert(siegsm_sms_decode(data.dcs, data.udl, data.data, bytes, text) == 0);
	assert(!strcmp(text, s));
	assert(siegsm_sms_decode(data.dcs, data.udl, data.data, bytes - 1, text) == -EINVAL);
}

static void split(void) {
	struct siegsm_sms_data parts[SIEGSM_SMS_PARTS];
	char text[482];
	assert(siegsm_sms_split("", 0, NULL) == -EINVAL);
	assert(siegsm_sms_split("Hi", 1, parts) == 1 && !parts[0].udhi);
	memset(text, 'a', 151);
	strcpy(text + 151, "^12345678");
	assert(siegsm_sms_split(text, 0xabcd, parts) == 2);
	assert(parts[0].udl == 159 && parts[1].udl == 18);
	assert(!memcmp(parts[1].data, (uint8_t[]){6, 8, 4, 0xab, 0xcd, 2, 2}, 7));
	assert((parts[1].data[7] & 127) == 27);
	memset(text, '^', 480);
	text[480] = 0;
	assert(siegsm_sms_split(text, 0, parts) == 7 && parts[0].udl == 160);
	memset(text, 'a', 478);
	strcpy(text + 478, "Ж");
	assert(siegsm_sms_split(text, 0, NULL) == 8);
	assert(siegsm_sms_split(text, 0, parts) == 8);
	assert(parts[0].dcs == 8 && parts[0].udl == 139 && parts[7].data[6] == 8);
	memset(text, 'a', 481);
	text[481] = 0;
	assert(siegsm_sms_split(text, 0, parts) == -E2BIG);
}

static void expect(uint8_t dcs, unsigned udl, const uint8_t *data, size_t n, const char *want) {
	char text[SIEGSM_SMS_TEXT];
	assert(siegsm_sms_decode(dcs, udl, data, n, text) == 0);
	assert(!strcmp(text, want));
}

/* A refused message is lost, so whatever is well-formed decodes to something. */
static void tolerant(void) {
	const uint8_t emoji[] = {0, 'A', 0xd8, 0x3d, 0xde, 0x00, 0, 'B'};
	expect(8, 8, emoji, 8, "A😀B");
	expect(8, 4, emoji, 4, "A\xef\xbf\xbd");     /* a high surrogate at the end */
	expect(8, 4, emoji + 4, 4, "\xef\xbf\xbd" "B"); /* a low one alone */
	const uint8_t high[] = {0xd8, 0x3d, 0, 'x', 0, 0};
	expect(8, 6, high, 6, "\xef\xbf\xbdx\xef\xbf\xbd"); /* high without low, NUL */
	/* Escape and 'A', escape twice, escape at the end: A, space, nothing. */
	struct siegsm_sms_data d = {0};
	const uint8_t codes[] = {27, 'A', 27, 27, 27, 'e', 27};
	for (unsigned i = 0; i < sizeof(codes); i++) {
		unsigned bit = 7 * i;
		d.data[bit / 8] |= (uint8_t)(codes[i] << bit % 8);
		if (bit % 8 > 1)
			d.data[bit / 8 + 1] |= codes[i] >> (8 - bit % 8);
	}
	expect(0, 7, d.data, 7, "A €");
	const uint8_t data[] = {'h', 0, '\n', 0x7f, 0xff, '~'};
	const uint8_t eight[] = {4, 5, 0x14, 0x17, 0x44, 0xf4, 0xf7, 0x20, 0x28};
	for (unsigned i = 0; i < sizeof(eight); i++) {
		assert(siegsm_sms_coding(eight[i]) == SIEGSM_SMS_DATA);
		expect(eight[i], 6, data, 6, "h.\n..~");
	}
	const uint8_t gsm[] = {0, 3, 0x0c, 0x10, 0x40, 0x80, 0xbf, 0xc0, 0xd8, 0xf0, 0xf3};
	for (unsigned i = 0; i < sizeof(gsm); i++)
		assert(siegsm_sms_coding(gsm[i]) == SIEGSM_SMS_GSM7);
	const uint8_t ucs[] = {8, 9, 0x18, 0x1a, 0x48, 0xe0, 0xef};
	for (unsigned i = 0; i < sizeof(ucs); i++)
		assert(siegsm_sms_coding(ucs[i]) == SIEGSM_SMS_UCS2);
	expect(0, 0, data, 0, "");
}

int main(void) {
	split();
	tolerant();
	char text[SIEGSM_SMS_TEXT];
	struct siegsm_sms_data data;
	static const uint8_t hello[] = {0xe8, 0x32, 0x9b, 0xfd, 0x06};
	static const uint8_t privet[] = {4, 31, 4, 64, 4, 56, 4, 50, 4, 53, 4, 66};
	assert(siegsm_sms_encode("hello", &data) == 0 && !memcmp(data.data, hello, sizeof(hello)));
	assert(siegsm_sms_encode("Привет", &data) == 0 && !memcmp(data.data, privet, sizeof(privet)));
	roundtrip("Привет", 8, 12);
	roundtrip("€^{}[]~|", 0, 16);
	roundtrip("@£$¥èéùìòÇ", 0, 10);
	roundtrip("Ж中", 8, 4);
	unsigned used, limit;
	for (unsigned i = 1; i <= 161; i++) {
		memset(text, 'x', i);
		text[i] = 0;
		if (i <= 160)
			roundtrip(text, 0, i);
	}
	assert(siegsm_sms_length(text, &used, &limit) == -E2BIG && used == 161 && limit == 160);
	for (unsigned i = 0; i < 71; i++)
		memcpy(text + i * 2, "Я", 3);
	assert(siegsm_sms_length(text, &used, &limit) == -E2BIG && used == 71 && limit == 70);
	text[140] = 0;
	roundtrip(text, 8, 140);
	assert(siegsm_sms_encode("", &data) == -EINVAL);
	assert(siegsm_sms_encode("🌐", &data) == -EILSEQ);
	assert(siegsm_sms_encode("\xe2\x82", &data) == -EILSEQ);
	assert(siegsm_sms_encode("\xed\xa0\x80", &data) == -EILSEQ);
	assert(siegsm_sms_decode(8, 1, hello, 1, text) == -EINVAL);
	assert(siegsm_sms_decode(0, 161, hello, 5, text) == -EINVAL);
	assert(siegsm_sms_decode(4, 6, hello, 5, text) == -EINVAL);
	return 0;
}
