/* SPDX-License-Identifier: MIT */
/* Layer 1's bridge for test_sim_pin.c, apart from layer23's sources, whose names clash. */
#include "../../../src/l1.c"

int test_l1_sim_request(const uint8_t *apdu, size_t n) {
	uint8_t buf[MSG_MAX] = {L1CTL_SIM_REQ};

	memcpy(buf + sizeof(struct l1ctl_hdr), apdu, n);
	return request(buf, n + sizeof(struct l1ctl_hdr));
}
