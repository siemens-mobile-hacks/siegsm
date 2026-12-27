/* SPDX-License-Identifier: MIT */
/* The calibration's channel order and the RXLEV of a power (l1_agc.h). Pure. */
#include "l1_agc.h"

/* Positions of each band in the calibration's channel order, and their first scan index. */
static const struct {
	uint16_t positions;
	uint16_t first_index;
} BANDPOS[L1HW_RF_BANDS] = {
        {174, 0},   /* GSM900: E-GSM 975-1023, then 0-124 */
        {374, 174}, /* DCS1800 512-885 */
        {299, 548}, /* PCS1900 512-810 */
        {124, 847}, /* GSM850 128-251 */
};

unsigned int l1_agc_positions(uint8_t band) {
	return band < L1HW_RF_BANDS ? BANDPOS[band].positions : 0;
}

unsigned int l1_agc_position_index(uint8_t band, unsigned int pos) {
	if (band >= L1HW_RF_BANDS || pos >= BANDPOS[band].positions)
		return L1HW_RF_CHANNELS;
	if (band == L1HW_RF_GSM900)
		return pos < 49u ? 125u + pos : pos - 49u; /* 975.. after 0-124 in the scan order */
	return BANDPOS[band].first_index + pos;
}

uint8_t l1_agc_rxlev(int32_t power_x8) {
	int32_t rxlev = 110 - (power_x8 + 7) / 8;

	return (uint8_t)(rxlev < 0 ? 0 : rxlev > 63 ? 63 : rxlev);
}
