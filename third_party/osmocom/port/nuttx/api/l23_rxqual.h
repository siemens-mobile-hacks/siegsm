/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

/* TS 45.008 section 8.2.4. Control blocks have 456 coded bits. Each
 * threshold doubles from 0.2%. Compare totals before rounding the BER. */
static inline uint8_t l23_control_rxqual(uint32_t errors, uint32_t blocks) {
	if (!blocks)
		return 0;
	uint64_t threshold = (uint64_t)blocks * 456u;
	uint8_t quality = 0;
	while (quality < 7 && (uint64_t)errors * 500u >= threshold) {
		quality++;
		threshold *= 2u;
	}
	return quality;
}
