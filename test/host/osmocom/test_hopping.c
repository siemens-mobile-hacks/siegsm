/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <osmocom/gsm/gsm0502.h>
#include <osmocom/gsm/gsm_utils.h>
#include "l1_internal.h"
#include "l1_agc.h"

int main(void) {
	const uint8_t data[] = {0x28, 1};
	struct l1_agc_src src = {0};
	assert(l1_band_mask(&src) == 0x1B);
	src = (struct l1_agc_src){data, 1, 0, true};
	assert(l1_band_mask(&src) == 0x1B);
	src.size = 2;
	assert(l1_band_mask(&src) == 0x128);
	struct l1_agc_src table = {0};
	assert(l1_usable_bands(&src, &table) == 0x108);
	table.found = true;
	assert(l1_usable_bands(&src, &table) == 0x128);

	struct gsm_l1_channel serving = {GSM_L1_BAND_GSM900, 25};
	struct gsm_l1_assignment a = {.carrier.band = GSM_L1_BAND_DCS1800};
	for (unsigned int i = 0; i < 64; i++)
		a.ma[i] = 512 + 3 * i;
	for (a.count = 1; a.count <= 64; a.count++) {
		for (a.hsn = 0; a.hsn < 64; a.hsn++) {
			for (unsigned int i = 0; i < 256; i++) {
				struct gsm_time t;
				uint32_t fn = i < 128 ? i : 2715648u - 64 + (i - 128) * 1327u;
				a.maio = i % a.count;
				gsm_fn2gsmtime(&t, fn % 2715648u);
				struct gsm_l1_channel c = l1_assigned_carrier(&a, serving, fn);
				assert(c.band == GSM_L1_BAND_DCS1800);
				assert(c.arfcn == gsm0502_hop_seq_gen(&t, a.hsn, a.maio, a.count, a.ma));
			}
		}
	}
	assert(!l1_frequency_due(42431, 0));
	assert(l1_frequency_due(42432, 0));
	assert(l1_frequency_due(42433, 0));
	assert(!l1_frequency_due(0, 32023));
	assert(l1_frequency_due(0, 32024));
	static struct l1_sched_state s;
	s.cell = serving;
	s.dm_tch = true;
	s.tch_phase = 2;
	s.freq_pending = true;
	s.freq_tsc = 3;
	s.pending_freq = (struct gsm_l1_assignment){
		.carrier.band = GSM_L1_BAND_DCS1800, .count = 2, .ma = {512, 513},
	};
	l1_select_dedicated(&s, 42431);
	assert(s.freq_pending && !s.tch_restart && s.dm_carrier.arfcn == 25);
	l1_select_dedicated(&s, 42432);
	assert(!s.freq_pending && s.tch_restart && s.dm_tsc == 3 && s.dm_carrier.arfcn == 512);
	s.tch_restart = false;
	l1_select_dedicated(&s, 42433);
	assert(!s.tch_restart && s.dm_carrier.arfcn == 513);
	return 0;
}
