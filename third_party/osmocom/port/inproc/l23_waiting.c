/* SPDX-License-Identifier: MIT */
/* The mailbox indications on the SIM: record 1 of EF-MWIS (TS 51.011 10.3.45), and CPHS's voice
 * message waiting flags, whose first digit is line 1: A on, 5 off. */
#include <string.h>

#include <siegsm/l23/osmo_l23_waiting.h>

#include "l23_files.h"

static l23_waiting_fn told;
static uint8_t mwis[16], flags[2];
static size_t mwis_n, flags_n;

void osmo_l23_waiting_callback(l23_waiting_fn fn) {
	told = fn;
}

void l23_waiting_forget(void) {
	mwis_n = flags_n = 0;
}

void l23_waiting_status(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)record;
	(void)count;
	if (n < 1 + L23_WAITING_KINDS)
		return;
	mwis_n = n < sizeof(mwis) ? n : sizeof(mwis);
	memcpy(mwis, data, mwis_n);
}

void l23_waiting_cphs(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)record;
	(void)count;
	flags_n = n < sizeof(flags) ? n : sizeof(flags);
	memcpy(flags, data, flags_n);
}

void l23_waiting_end(int result, bool valid) {
	uint8_t count[L23_WAITING_KINDS] = {0};

	(void)result;
	(void)valid;
	if (mwis_n && mwis[0] != 0xff) {
		for (unsigned i = 0; i < L23_WAITING_KINDS; i++)
			if (mwis[0] >> i & 1)
				count[i] = mwis[1 + i] ? mwis[1 + i] : L23_WAITING_SOME;
	} else if (flags_n && ((flags[0] & 15) == 0xa || (flags[0] & 15) == 5)) {
		count[L23_WAITING_VOICE] = (flags[0] & 15) == 0xa ? L23_WAITING_SOME : 0;
	} else {
		return;
	}
	if (told)
		told(count);
}

void osmo_l23_waiting_keep(const uint8_t count[L23_WAITING_KINDS]) {
	if (mwis_n) {
		uint8_t before[sizeof(mwis)];

		memcpy(before, mwis, mwis_n);
		mwis[0] = 0;
		for (unsigned i = 0; i < L23_WAITING_KINDS; i++) {
			mwis[0] |= (uint8_t)((count[i] != 0) << i);
			mwis[1 + i] = count[i] == L23_WAITING_SOME ? 0 : count[i];
		}
		if (memcmp(before, mwis, mwis_n))
			l23_sim_update(DF_GSM, 0x6fca, 1, mwis, mwis_n);
	}
	if (flags_n) {
		uint8_t line1 = (uint8_t)((flags[0] & 0xf0) | (count[L23_WAITING_VOICE] ? 0xa : 5));

		if (line1 != flags[0]) {
			flags[0] = line1;
			l23_sim_update(DF_GSM, 0x6f11, 0, flags, flags_n);
		}
	}
}
