/* SPDX-License-Identifier: MIT */
#include <errno.h>

#include "l1_modu_cal.h"

int l1_modu_check(const struct l1_agc_src *b) {
	if (!b->found)
		return -ENOENT;
	if (b->version != L1_MODU_VERSION || b->size != L1_MODU_SIZE)
		return -EINVAL;
	return 0;
}

void l1_modu_params(const uint8_t block[L1_MODU_SIZE], unsigned int band, bool iq_setup,
        enum l1hw_rf_tx_layout layout, uint16_t params[L1_MODU_WORDS]) {
	/* words 2-3, 4-5 and 6-7 are the pairs of bands 0, 1 and 2; words 0-1 the default */
	unsigned int pair = band < 3u ? 2u * band + 2u : 0u;

	for (unsigned int i = 0; i < 2u; i++)
		params[i] = (uint16_t)(block[2u * (pair + i)] | block[2u * (pair + i) + 1u] << 8);
	for (unsigned int i = 2u; i < 5u; i++)
		params[i] = (uint16_t)(block[2u * (i + 6u)] | block[2u * (i + 6u) + 1u] << 8);
	params[5] = layout == L1HW_RF_TX_E71 ? 24u : 21u;
	params[6] = iq_setup;
	params[7] = (uint16_t)(block[22] | block[23] << 8);
	params[8] = layout == L1HW_RF_TX_EL71 ? 8u : 10u;
}
