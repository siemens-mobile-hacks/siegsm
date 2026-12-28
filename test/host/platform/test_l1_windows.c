/* SPDX-License-Identifier: MIT */
/* The FCCH search's windows: the group enables of each step against the stock's (EL71 A0CAFB30,
 * FW89's doc/hw/gsm-l1.md fact 14), and an event for each group they enable below the fixed ones. */
#include <assert.h>
#include <string.h>

#include "l1_internal.h"

volatile bool l1_tx_allowed;
static enum l1hw_rf_tx_layout layout;
enum l1hw_rf_tx_layout l1hw_rf_tx_layout(void) { return layout; }

static void check_s68(void) {
	layout = L1HW_RF_TX_S68;
	for (unsigned mode = 0; mode < 4; mode++) {
		bool normal = mode & 1, high = mode & 2;
		for (unsigned ta = 0; ta < 64; ta++) {
			struct l1_win *w = l1_win_begin();
			l1_tx_allowed = false;
			l1_win_tx(w, high, ta, normal);
			assert(!w->n);
			l1_tx_allowed = true;
			l1_win_tx(w, high, ta, normal);
			unsigned pa = 0, ramp = 0, tx = 0;
			unsigned end = normal ? 0x15A4 : 0x13C4;
			assert(w->ev[0].op == L1HW_TPU_ADVANCE);
			assert(w->ev[0].tick == ((0u - ta * 8) & 0x7FFF));
			for (unsigned i = 1; i + 1 < w->n; i++) {
				const struct l1hw_tpu_event *e = &w->ev[i];
				assert(i == 1 || e->tick > w->ev[i - 1].tick);
				assert(e->tick >= 0xF02 && e->tick <= end + 10);
				if (e->triggers == L1HW_TPU_DEC(L1HW_TPU_TXON)) {
					assert(!tx && e->tick == 0x1000);
					tx++;
				}
				if (e->triggers & L1HW_TPU_TOUT(4)) {
					assert(tx == 1 && pa < 2);
					assert(e->op == (pa ? L1HW_TPU_CLEAR : L1HW_TPU_SET));
					assert(e->tick == (pa ? end - 12 : 0x105A));
					pa++;
				}
				if (e->triggers == 0x30 || e->triggers == 0x31) {
					assert(pa == 1 && e->triggers == 0x30 + ramp);
					assert(e->tick == (ramp ? end - 0x54 : 0x107A));
					ramp++;
				}
				if (e->triggers == L1HW_TPU_DEC(L1HW_TPU_TXOFF)) {
					assert(tx == 1 && pa == 2 && e->tick == end);
					tx++;
				}
			}
			assert(pa == 2 && ramp == 2 && tx == 2);
			assert(w->ev[w->n - 1].op == L1HW_TPU_ADVANCE && !w->ev[w->n - 1].tick);
			assert((w->groups & 12) == (high ? 8u : 4u));
			unsigned length = normal ? 27u : 22u;
			assert(w->n == length);
			w = l1_win_begin();
			w->n = L1HW_TPU_MAX_EVENTS - length;
			l1_win_tx(w, high, ta, normal);
			assert(w->n == L1HW_TPU_MAX_EVENTS - length && !w->groups);
		}
	}
	layout = L1HW_RF_TX_EL71;
}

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
	check_s68();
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
