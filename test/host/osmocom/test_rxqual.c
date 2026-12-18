/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <siegsm/l23/l23_rxqual.h>

int main(void) {
	const int8_t level[] = {-105, -75, -90, -47, -75, -88, -80, -62, -128, -49};
	const uint8_t bsic[] = {0, 1, 2, 8, 3, 4, 5, 6, 7, 64};
	uint8_t indices[6];
	assert(l23_rank_neighbours(10, level, bsic, 1, indices) == 6);
	const uint8_t expected[] = {7, 1, 4, 6, 5, 2};
	for (unsigned i = 0; i < 6; i++)
		assert(indices[i] == expected[i]);
	assert(l23_rank_neighbours(10, level, bsic, 2, indices) == 1 && indices[0] == 3);
	assert(!l23_rank_neighbours(10, level, bsic, 0, indices));
	assert(l23_control_rxqual(0, 0) == 0);
	assert(l23_control_rxqual(0, 1) == 0);
	assert(l23_control_rxqual(1, 1) == 1);
	assert(l23_control_rxqual(1, 2) == 0);
	for (unsigned int q = 0; q < 7; q++) {
		unsigned int boundary = 456u << q;
		assert(l23_control_rxqual(boundary - 1, 500) == q);
		assert(l23_control_rxqual(boundary, 500) == q + 1);
	}
	assert(l23_control_rxqual(UINT32_MAX, 1) == 7);
	assert(l23_control_rxqual(1, UINT32_MAX) == 0);
	return 0;
}
