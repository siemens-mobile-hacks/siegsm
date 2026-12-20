/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <string.h>
#include <osmocom/gsm/gsm23003.h>
#include <osmocom/gsm/gsm48.h>

int main(void) {
	static const uint8_t records[][3] = {
		{0xff, 0xff, 0xff}, /* empty SIM LOCI */
		{0x00, 0xf1, 0x10}, /* 001-01 */
		{0x00, 0x51, 0x61}, /* 001-165 */
		{0x00, 0x11, 0x00}, /* 001-001 */
	};
	for (unsigned i = 0; i < sizeof(records) / sizeof(records[0]); i++) {
		struct osmo_plmn_id plmn;
		uint8_t encoded[3];
		osmo_plmn_from_bcd(records[i], &plmn);
		osmo_plmn_to_bcd(encoded, &plmn);
		assert(memcmp(encoded, records[i], sizeof(encoded)) == 0);

		uint8_t original[6] = {0, 0, 0, 0xff, 0xff, 0xff};
		struct gprs_ra_id ra = {0};
		struct gsm48_ra_id result;
		memcpy(original, records[i], 3);
		gsm48_parse_ra(&ra, original);
		gsm48_encode_ra(&result, &ra);
		assert(memcmp(&result, original, sizeof(original)) == 0);
	}
	return 0;
}
