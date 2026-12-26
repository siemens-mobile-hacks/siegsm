/* SPDX-License-Identifier: MIT */
#include "l1_pktqual.h"

#define BLOCKS_MAX 64u

void l1_pktqual_reset(struct l1_pktqual *q) {
	q->sum = 0;
	q->blocks = 0;
	q->sign_var = L1_PKTQUAL_NO_VAR;
}

void l1_pktqual_restart(struct l1_pktqual *q) {
	q->sum = 0;
	q->blocks = 0;
}

/* EL71 A0B1B134 and A0B1B61E: on a hopping channel the carriers' powers differ, so the bursts on the
 * BCCH carrier and those off it don't mix; the larger group counts, with at least three bursts. */
void l1_pktqual_block(struct l1_pktqual *q, const uint16_t level[4], unsigned int bcch) {
	unsigned int n = (unsigned int)__builtin_popcount(bcch & 15u);
	uint32_t total = 0, squares = 0;
	int32_t mean;

	if (n < 3u) {
		bcch = ~bcch;
		n = 4u - n;
	}
	if (n < 3u)
		return;
	for (unsigned int i = 0; i < 4; i++)
		if (bcch >> i & 1u)
			total += level[i];
	mean = (int32_t)(total / n);
	for (unsigned int i = 0; i < 4; i++) {
		int32_t d = (int32_t)level[i] - mean;

		if (bcch >> i & 1u)
			squares += (uint32_t)(d * d);
	}
	if (q->blocks == BLOCKS_MAX) {
		q->sum /= 2u;
		q->blocks /= 2u;
	}
	q->sum += squares * (6u / (n - 1u));
	q->blocks++;
	/* Steps of 0.25 dB^2. */
	uint32_t var = q->sum / (6u * 16u) / q->blocks;

	q->sign_var = var > L1_PKTQUAL_NO_VAR ? L1_PKTQUAL_NO_VAR : (uint8_t)var;
}
