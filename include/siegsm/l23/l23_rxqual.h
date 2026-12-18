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

/* Insertion into the six strongest cells. Preserve SI5 order on ties and
 * return the BA indices, even when permitted cells are sparse. */
static inline unsigned l23_rank_neighbours(unsigned count, const int8_t *level, const uint8_t *bsic,
        uint8_t permitted, uint8_t indices[6]) {
	unsigned n = 0;
	for (unsigned i = 0; i < count && i < 32; i++) {
		if (level[i] < -110 || level[i] > -47 || bsic[i] >= 64 ||
		    !(permitted & (1u << (bsic[i] >> 3))))
			continue;
		unsigned pos = 0;
		while (pos < n && level[indices[pos]] >= level[i])
			pos++;
		if (pos == 6)
			continue;
		if (n < 6)
			n++;
		for (unsigned j = n - 1; j > pos; j--)
			indices[j] = indices[j - 1];
		indices[pos] = i;
	}
	return n;
}
