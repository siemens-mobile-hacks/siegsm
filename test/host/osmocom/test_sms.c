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

int main(void) {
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
	assert(siegsm_sms_decode(4, 5, hello, 5, text) == -ENOTSUP);
	return 0;
}
