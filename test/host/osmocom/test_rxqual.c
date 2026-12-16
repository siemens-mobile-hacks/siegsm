/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include "l23_rxqual.h"

int main(void) {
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
