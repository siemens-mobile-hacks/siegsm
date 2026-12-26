/* SPDX-License-Identifier: MIT */
#include <limits.h>

#include <osmocom/gsm/gsm48.h>
#include <osmocom/gsm/protocol/gsm_04_08.h>
#include <osmocom/gsm/tlv.h>

#include <siegsm/l23/osmo_l23_time.h>
#include <siegsm/port/os.h>

#include "../../../../src/events.h"
#include "l23_names.h"

#define ZONE_MAX_QUARTERS (14 * 4)

/* Two digits, the tens in the low nibble (TS 23.040 9.1.2.3); -1: not digits. */
static int digits(uint8_t b) {
	unsigned tens = b & 0x0f, ones = b >> 4;

	return tens > 9 || ones > 9 ? -1 : (int)(tens * 10 + ones);
}

/* Quarters of an hour, with the sign in bit 4 (TS 23.040 9.2.3.11). */
static bool zone_decode(uint8_t b, int16_t *min) {
	int q = digits(b & 0xf7);

	if (q < 0 || q > ZONE_MAX_QUARTERS)
		return false;
	*min = (int16_t)(b & 0x08 ? -q * 15 : q * 15);
	return true;
}

static bool utc_decode(const uint8_t *b, int64_t *utc) {
	static const uint8_t month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	int v[6];

	for (unsigned i = 0; i < 6; i++)
		if ((v[i] = digits(b[i])) < 0)
			return false;
	bool leap = v[0] % 4 == 0; /* 2000 to 2099 */
	if (v[1] < 1 || v[1] > 12 || v[2] < 1 ||
	    v[2] > month_days[v[1] - 1] + (v[1] == 2 && leap) || v[3] > 23 || v[4] > 59 || v[5] > 59)
		return false;
	int64_t days = 10957 + v[0] * 365 + (v[0] + 3) / 4 + v[2] - 1;
	for (int m = 1; m < v[1]; m++)
		days += month_days[m - 1] + (m == 2 && leap);
	*utc = days * 86400 + v[3] * 3600 + v[4] * 60 + v[5];
	return true;
}

bool osmo_l23_time_decode(const uint8_t *ies, size_t len, struct siegsm_network_time *out) {
	struct tlv_parsed tp;

	out->has_utc = out->has_zone = out->has_dst = false;
	out->utc = 0;
	out->zone_min = 0;
	out->dst_hours = 0;
	if (len > INT_MAX || tlv_parse(&tp, &gsm48_mm_att_tlvdef, ies, (int)len, 0, 0) < 0)
		return false;
	if (TLVP_PRES_LEN(&tp, GSM48_IE_NET_TIME_TZ, 7)) {
		const uint8_t *t = TLVP_VAL(&tp, GSM48_IE_NET_TIME_TZ);

		out->has_utc = utc_decode(t, &out->utc);
		out->has_zone = zone_decode(t[6], &out->zone_min);
	}
	if (!out->has_zone && TLVP_PRES_LEN(&tp, GSM48_IE_UTC, 1))
		out->has_zone = zone_decode(*TLVP_VAL(&tp, GSM48_IE_UTC), &out->zone_min);
	if (TLVP_PRES_LEN(&tp, GSM48_IE_NET_DST, 1)) {
		uint8_t dst = *TLVP_VAL(&tp, GSM48_IE_NET_DST) & 3;

		out->has_dst = dst != 3;
		out->dst_hours = dst != 3 ? dst : 0;
	}
	return out->has_utc || out->has_zone;
}

void osmo_l23_time_rx(const uint8_t *ies, size_t len) {
	struct siegsm_network_time t = {.received_us = siegsm_time_us()};

	if (osmo_l23_time_decode(ies, len, &t))
		siegsm_event_network_time(&t);
	l23_names_received(ies, len);
}
