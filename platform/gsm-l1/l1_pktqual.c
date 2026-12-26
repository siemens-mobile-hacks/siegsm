/* SPDX-License-Identifier: MIT */
#include <string.h>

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

/* 2^(n/2), 16 fraction bits. */
static uint32_t half_power(unsigned int n) {
	return (n & 1u ? 0x16A0Au : 0x10000u) << (n >> 1);
}

void l1_interf_reset(struct l1_interf *f, unsigned int tn, unsigned int n_avg) {
	memset(f, 0, sizeof(*f));
	f->tn = (uint8_t)tn;
	f->n = (uint8_t)(8u - tn < L1_INTERF_SLOTS ? 8u - tn : L1_INTERF_SLOTS);
	f->n_avg = (uint8_t)(n_avg < 15u ? n_avg : 15u);
}

/* EL71 A0B1BE1C: the plain mean of the first 2^(n/2) samples, then the weight 2^(-n/2). */
static void filter(struct l1_interf *f, unsigned int i, uint16_t level) {
	uint32_t window = half_power(f->n_avg) >> 16;
	uint32_t x = (uint32_t)level << 8;

	if (f->slot[i].count == L1_INTERF_FIRST) {
		int64_t d = (int64_t)x - f->slot[i].value;

		f->slot[i].value = (uint32_t)(f->slot[i].value + d * 65536 / half_power(f->n_avg));
		return;
	}
	f->slot[i].value += x;
	if (++f->slot[i].count == window) {
		f->slot[i].value /= window;
		f->slot[i].count = L1_INTERF_FIRST;
	}
}

/* EL71 A0B1BF8A: the lower number is the stronger level. */
bool l1_interf_frame(struct l1_interf *f, const uint16_t level[L1_INTERF_SLOTS]) {
	if (!f->half) {
		memcpy(f->level, level, sizeof(f->level));
		f->half = true;
		return false;
	}
	f->half = false;
	for (unsigned int i = 0; i < f->n; i++) {
		if (level[i] < f->level[i])
			f->level[i] = level[i];
		if (f->level[i] != L1_INTERF_NONE)
			filter(f, i, f->level[i]);
	}
	return true;
}

/* EL71 A0E11D34: 0 above C, then steps of 2 dB below it. */
uint8_t l1_interf_level(const struct l1_interf *f, unsigned int tn, uint8_t c) {
	unsigned int i = tn - f->tn;

	if (tn < f->tn || i >= f->n || f->slot[i].count != L1_INTERF_FIRST)
		return L1_NO_I_LEVEL;
	int32_t below = (int32_t)((f->slot[i].value + 0x7FFu) >> 11) - (110 - c);

	return below < 0 ? 0 : below >= 28 ? 15u : (uint8_t)(below / 2 + 1);
}

/* EL71 A0D903C2. */
uint32_t l1_interf_age(unsigned int n_avg) {
	return (26u * (half_power(n_avg < 15u ? n_avg : 15u) >> 8)) >> 8;
}
