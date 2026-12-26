/* SPDX-License-Identifier: MIT */
/* The FCCH search's windows: the group enables of each step against the stock's (EL71 A0CAFB30,
 * FW89's doc/hw/gsm-l1.md fact 14), and an event for each group they enable below the fixed ones. */
#include <assert.h>

#include "l1_internal.h"

volatile bool l1_tx_allowed;

static uint32_t enables, groups;

void l1hw_tpu_publish(unsigned int bank, const struct l1hw_tpu_event *events, size_t n, uint32_t tger) {
	(void)bank;
	enables = tger;
	groups = 0;
	for (size_t i = 0; i < n; i++)
		groups |= L1HW_TPU_GROUP(events[i].group);
}

int main(void) {
	static const struct {
		enum l1_fcch_step step;
		uint32_t enables;
	} stock[] = {{L1_FCCH_PREP, 0x8000C041u}, {L1_FCCH_START, 0x8000C003u}, {L1_FCCH_HOLD, 0x8000C001u}};

	for (unsigned int i = 0; i < 3; i++) {
		l1_publish_fcch(0, stock[i].step);
		assert(enables == stock[i].enables);
		assert(!(enables & 0x3FFEu & ~groups));
	}
	return 0;
}
