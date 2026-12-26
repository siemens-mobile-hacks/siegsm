/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <string.h>

#include "gmm_pdu.c"
#include "l23_ra_capability.h"

static struct osmocom_ms ms;

unsigned int osmo_l23_ra_capability(uint8_t *out, unsigned int size) {
	return l23_ra_capability(&ms, out, size);
}

struct entry {
	uint8_t tech, power;
};

static unsigned int bits(const uint8_t *data, unsigned int *at, unsigned int n) {
	unsigned int value = 0;

	for (; n; n--, ++*at)
		value = value << 1 | (data[*at / 8] >> (7 - *at % 8) & 1);
	return value;
}

/* The capability that Attach and RA Update send, decoded: the full entry, then the others. */
static unsigned int decode(struct entry *out) {
	struct msgb *msg = msgb_alloc(64, "capability");

	/* Both append the LV to a partially built message. */
	memset(msg->tail, 0xff, msgb_tailroom(msg));
	msgb_put_u8(msg, 0x55);
	assert(encode_ms_ra_acc_cap(NULL, msg) == 0);
	msgb_put_u8(msg, 0xaa);
	assert(msg->data[0] == 0x55 && msgb_length(msg) == msg->data[1] + 3u);
	assert(msg->data[msgb_length(msg) - 1] == 0xaa);

	const uint8_t *v = msg->data + 2;
	unsigned int at = 0, n = 1;
	out[0].tech = bits(v, &at, 4);
	unsigned int end = bits(v, &at, 7);
	end += at;
	out[0].power = bits(v, &at, 3);
	at = end;
	if (bits(v, &at, 1)) {
		assert(bits(v, &at, 4) == 0xf);
		end = bits(v, &at, 7);
		end += at;
		while (bits(v, &at, 1)) {
			out[n].tech = bits(v, &at, 4);
			out[n++].power = bits(v, &at, 3);
			assert(bits(v, &at, 2) == 0);
		}
		assert(at == end && !bits(v, &at, 1));
	}
	assert((at + 7) / 8 == msg->data[1]);
	msgb_free(msg);
	return n;
}

static bool is(uint16_t arfcn, const struct entry *want, unsigned int n) {
	struct entry got[5];

	ms.cellsel.selected = true;
	ms.cellsel.sel_arfcn = arfcn;
	return decode(got) == n && !memcmp(got, want, n * sizeof(*want));
}

int main(void) {
	const uint8_t dual[] = {0x14, 0xd3, 0x02, 0x28, 0x40, 0x40, 0x7c, 0x5c, 0xc8, 0x00};
	uint8_t out[16];

	/* The application says nothing: the encoder's own. */
	assert(decode((struct entry[5]){{0}}) == 2);

	ms.settings.class_900 = ms.settings.class_850 = 4;
	ms.settings.class_dcs = ms.settings.class_pcs = 1;
	ms.settings.a5_1 = 1;

	/* A phone with one band. */
	ms.settings.pcs = 1;
	assert(is(600 | ARFCN_PCS, (struct entry[]){{4, 1}}, 1));
	ms.settings.pcs = 0;
	ms.settings.dcs = 1;
	assert(is(600, (struct entry[]){{3, 1}}, 1));
	ms.settings.dcs = 0;
	ms.settings.p_gsm = 1;
	assert(is(30, (struct entry[]){{0, 4}}, 1));
	ms.settings.p_gsm = 0;
	ms.settings.gsm_850 = 1;
	assert(is(130, (struct entry[]){{7, 4}}, 1));

	/* The serving band comes first. */
	ms.settings.gsm_850 = 0;
	ms.settings.p_gsm = ms.settings.e_gsm = ms.settings.dcs = 1;
	assert(is(30, (struct entry[]){{1, 4}, {3, 1}}, 2));
	assert(osmo_l23_ra_capability(out, sizeof(out)) == sizeof(dual) && !memcmp(out, dual, sizeof(dual)));
	ms.settings.pcs = 1;
	assert(is(980, (struct entry[]){{1, 4}, {3, 1}, {4, 1}}, 3));
	assert(is(600, (struct entry[]){{3, 1}, {1, 4}, {4, 1}}, 3));
	assert(is(600 | ARFCN_PCS, (struct entry[]){{4, 1}, {1, 4}, {3, 1}}, 3));
	ms.settings.gsm_850 = 1;
	assert(is(130, (struct entry[]){{7, 4}, {1, 4}, {3, 1}, {4, 1}}, 4));
	return 0;
}
