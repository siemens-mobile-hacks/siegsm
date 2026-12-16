/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <hal/tpu.h>
#include <platform/dsp.h>
#include "l1_internal.h"

struct l1_sched_state l1;
static unsigned int ticks, starts, idles, claims, mode;

void dsp_xram_claim(void) {
	assert(claims == 0);
	claims++;
}

void dsp_xram_release(void) {
	assert(claims == 1);
	claims--;
}

void hal_tpu_frame_ticks(uint32_t n) {
	ticks = n;
}

bool l1_dsp_pending(void) {
	return false;
}

int l1_dsp_send(uint16_t id, const uint16_t *params, size_t n) {
	assert(id == L1_CMD_IDLE && !params && !n);
	idles++;
	return 0;
}

int l1_dsp_tch26(unsigned int tn, unsigned int tsc, uint32_t fn, uint8_t type, uint8_t sub) {
	assert(sub == (type == 9 ? (l1.dm_chan_nr >> 3) & 1u : 0u));
	assert(claims && tn == l1.dm_tn && tsc == 3 && fn == l1.fn + 1);
	mode = type;
	starts++;
	return 0;
}

static void check_quality(void) {
	for (unsigned tn = 0; tn < 8; tn++) {
		l1.dm_tn = tn;
		uint32_t start = tn * 13;
		for (unsigned run = 0; run < 5; run++) {
			for (unsigned n = 0; n < 104; n++) {
				uint32_t fn = start + n;
				bool sid = fn % 104 == 59;
				int facch = run == 3 && sid ? 32 : -1;
				unsigned speech = run == 1 && sid ? 20 : run == 2 && !sid ? 2 :
				        run == 4 && sid ? 0xffff : 0;
				l1_tch_measure(fn, facch, speech, n == 95 ? 0 : -1);
			}
			l1_tch_measure(start + 104, -1, 0, -1);
			static const int expected[] = {0, 0x41, 2, 0x41, -1};
			assert(gsm_l1_tch_quality() == expected[run]);
			start += 104;
		}
	}
}

static void check_half(void) {
	for (unsigned int tn = 0; tn < 8; tn++) {
		unsigned int nr0 = GSM_L1_CHAN_TCHH(0) | tn;
		unsigned int nr1 = GSM_L1_CHAN_TCHH(1) | tn;
		for (unsigned int fn = 0; fn < 104; fn++) {
			assert(l1_tch_burst(fn, nr0) != l1_tch_burst(fn, nr1));
			assert(l1_tch_burst(fn, GSM_L1_CHAN_TCHF | tn));
		}
		for (unsigned int sub = 0; sub < 2; sub++) {
			unsigned int nr = sub ? nr1 : nr0;
			assert(gsm_l1_traffic(nr) && gsm_l1_channel_type(nr, 1) == 9);
			assert(!gsm_l1_channel_type(nr, 33) && !gsm_l1_channel_type(nr, 65));
			unsigned int phase = gsm_l1_tch_phase(nr, tn);
			assert(phase == (tn & 6u) + sub);
			unsigned int start = 104 + 13 * phase;
			l1.dm_tn = tn;
			l1.dm_chan_nr = nr;
			for (unsigned int run = 0; run < 3; run++, start += 104) {
				unsigned int bursts = 0;
				for (unsigned int fn = start; fn < start + 104; fn++) {
					bursts += l1_tch_burst(fn, nr);
					if ((fn - start) % 26 == 12)
						assert(l1_tch_burst(fn, nr));
					unsigned int sid = fn % 52 == (sub ? 20u : 7u);
					int facch = run == 2 && fn % 52 == (sub ? 24u : 7u) ? 0 : -1;
					l1_tch_measure(fn, facch, run && sid ? 12 : 0, fn == start + 95 ? 0 : -1);
				}
				l1_tch_measure(start + 104, -1, 0, -1);
				assert(bursts == 52);
				assert(gsm_l1_tch_quality() == (run == 1 ? 0x42 : 0));
			}
		}
	}
	l1.dm_chan_nr = 0;
}

int main(void) {
	check_quality();
	check_half();
	static const unsigned int last[] = {90, 103, 12, 25, 38, 51, 64, 77};
	static const unsigned int first[] = {12, 25, 38, 51, 64, 77, 90, 103};
	for (unsigned int tn = 0; tn < 8; tn++) {
		for (unsigned int n = 0; n < 104; n++) {
			uint32_t fn = 2715648u + last[tn] + n;
			assert(l1_sacch_age(fn, tn) == n);
			assert((n == 25) == ((fn + 1) % 104 == first[tn]));
		}
	}
	l1.dm = l1.dm_tch = l1.dsp_ready = true;
	l1.dm_tsc = 3;
	l1.dm_tn = 2;
	l1.tch_phase = 1;
	l1.tch_type = 1;
	l1_tch_frame_start();
	assert(starts == 1 && mode == 1 && ticks == HAL_TPU_FRAME_TICKS + 2 * 1250);
	ticks = 0;
	l1.tch_type = 2;
	l1.tch_restart = true;
	l1_tch_frame_start();
	assert(starts == 2 && mode == 2 && !ticks && !l1.tch_restart);

	/* The request for TN5 has already replaced dm_tn when phase 3 runs. */
	l1_tch_release();
	l1.tch_again = true;
	l1.dm_tn = 5;
	l1_tch_frame_start();
	assert(ticks == HAL_TPU_FRAME_TICKS + 6 * 1250 && l1.fn == 1);
	l1_tch_frame_start();
	assert(starts == 3 && ticks == HAL_TPU_FRAME_TICKS + 5 * 1250);
	l1_tch_release();
	l1.tch_again = true;
	l1.dm_tn = 1;
	l1_tch_release();
	l1_tch_frame_start();
	assert(ticks == HAL_TPU_FRAME_TICKS + 3 * 1250 && !l1.dm_tch);
	l1_tch_frame_start();
	assert(!claims && starts == 3 && idles == 2);

	l1.dm_tch = true;
	l1.tch_phase = 1;
	l1.dm_chan_nr = GSM_L1_CHAN_TCHH(1) | l1.dm_tn;
	l1.tch_type = gsm_l1_channel_type(l1.dm_chan_nr, 1);
	l1_tch_frame_start();
	assert(mode == 9);
	l1_tch_release();
	l1.dm_tn = 4;
	l1.tch_again = true;
	l1_tch_off();
	assert(!claims && !l1.tch_again && ticks == HAL_TPU_FRAME_TICKS + 7 * 1250);
	return 0;
}
