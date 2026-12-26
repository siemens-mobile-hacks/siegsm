/* SPDX-License-Identifier: MIT */
/* The FCCH search's windows: the group enables of each step against the stock's (EL71 A0CAFB30,
 * FW89's doc/hw/gsm-l1.md fact 14), and an event for each group they enable below the fixed ones. */
#include <assert.h>
#include <string.h>

#include "l1_internal.h"

volatile bool l1_tx_allowed;

static uint32_t enables, groups;
static struct l1hw_tpu_event ran[64];
static size_t ran_n;

void l1hw_tpu_publish(unsigned int bank, const struct l1hw_tpu_event *events, size_t n, uint32_t tger) {
	(void)bank;
	enables = tger;
	groups = 0;
	assert(n <= 64);
	memcpy(ran, events, n * sizeof(*events));
	ran_n = n;
	for (size_t i = 0; i < n; i++)
		groups |= L1HW_TPU_GROUP(events[i].group);
}

/* EL71 A0CBA324, A0CB9F28: four monitors, a timeslot apart, in tick order. */
static void check_interference(void) {
	struct l1_win *w = l1_win_begin();
	unsigned int rx = 0;

	l1_win_frame(w);
	l1_win_interference(w);
	l1_win_close(w);
	l1_publish(0, w);
	for (size_t i = 1; i < ran_n; i++)
		assert(ran[i].tick > ran[i - 1].tick);
	for (size_t i = 0; i < ran_n; i++)
		if (ran[i].triggers >> 6 == L1HW_TPU_MONON && ran[i].op == ran[1].op)
			assert(ran[i].tick == 0x256 + 1250 * rx++);
	assert(rx == 4 && ran_n == 2 + 4 * 6);
}

int main(void) {
	check_interference();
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
