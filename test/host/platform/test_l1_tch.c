/* SPDX-License-Identifier: MIT */
#include <assert.h>

#include <siegsm/port/l1hw.h>
#include "l1_internal.h"

/* Link the production request dispatch without emulating unrelated hardware. */
void l1_cancel_rach(void) {}
void l1_clear_neighbours(void) {}
void l1_pdch_reset(void) { assert(0); }
void l1_flush_scan(void) { assert(0); }
void l1_dsp_mon_index(unsigned int index) { (void)index; assert(0); }
void l1_set_neighbours(const struct gsm_l1_msg *m) { (void)m; assert(0); }
void l1_pdch_apply(const struct gsm_l1_msg *m) { (void)m; assert(0); }
void l1_queue_data(const struct gsm_l1_msg *m) { (void)m; assert(0); }
void l1_cipher_key(uint8_t algo, const uint8_t key[GSM_L1_KEY_BYTES], uint8_t len) {
	(void)algo;
	(void)key;
	(void)len;
	assert(0);
}
bool l1_rach_frame_ok(uint32_t fn) { (void)fn; assert(0); }
uint16_t l1_afc_start(void) { assert(0); }
void l1_afc_search_start(uint8_t band) { (void)band; assert(0); }
void l1_afc_tx_level(uint8_t pcl) { (void)pcl; }
void l1hw_afc_set(uint16_t value, bool enable) { (void)value; (void)enable; assert(0); }
void l1hw_dsp_shared_fill(unsigned int word, uint16_t value, size_t n) {
	(void)word;
	(void)value;
	(void)n;
	assert(0);
}
struct l1hw_rf_channel l1hw_rf_channel(unsigned int index) { (void)index; assert(0); }
unsigned int l1hw_rf_index(uint8_t band, uint16_t arfcn) {
	(void)band;
	(void)arfcn;
	assert(0);
}

static uint16_t facch_present;

uint16_t l1hw_dsp_shared_get(unsigned int word) {
	assert(word == L1_W_TCH_FACCH_PRESENT);
	return facch_present;
}

static unsigned int ticks, starts, idles, claims, mode, primes;

void l1_dsp_tch_ul(const uint8_t block[GSM_L1_BLOCK_BYTES], unsigned int base) {
	assert(base == L1_W_TCH_UL_FACCH);
	assert(block[0] == 1 && block[1] == 3 && block[2] == 1);
	for (unsigned i = 3; i < GSM_L1_BLOCK_BYTES; i++)
		assert(block[i] == 0x2b);
	primes++;
}

void l1hw_dsp_xram_claim(void) {
	assert(claims == 0);
	claims++;
}

void l1hw_dsp_xram_release(void) {
	assert(claims == 1);
	claims--;
}

void l1hw_tpu_frame_ticks(uint32_t n) {
	ticks = n;
}

bool l1_dsp_pending(void) {
	return false;
}

int l1_dsp_send(uint16_t id, const uint16_t *params, size_t n) {
	assert((id == L1_CMD_IDLE || id == L1_CMD_BB_OFF) && !params && !n);
	if (id == L1_CMD_IDLE)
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
			for (unsigned int run = 0; run < 6; run++, start += 104) {
				unsigned int bursts = 0;
				for (unsigned int fn = start; fn < start + 104; fn++) {
					bursts += l1_tch_burst(fn, nr);
					if ((fn - start) % 26 == 12)
						assert(l1_tch_burst(fn, nr));
					unsigned int sid = fn % 52 == (sub ? 20u : 7u);
					int facch = run == 2 && fn % 52 == (sub ? 24u : 7u) ? 0 : -1;
					unsigned test_frame = sub ? (run == 4 ? 25u : 17u) : 7u;
					facch_present = fn % 52 == test_frame &&
					        (run == 2 || ((run == 3 || run == 4) && fn < start + 52));
					if (run == 5)
						facch_present = fn % 52 == (sub ? 7u : 25u);
					l1_tch_measure(fn, facch, run && sid ? 12 : 0, fn == start + 95 ? 0 : -1);
				}
				l1_tch_measure(start + 104, -1, 0, -1);
				assert(bursts == 52);
				static const int expected[] = {0, 0x42, 0, 2, 2, 0x42};
				assert(gsm_l1_tch_quality() == expected[run]);
			}
		}
	}
	l1.dm_chan_nr = 0;
}

static void check_reassignment(void) {
	struct gsm_l1_msg param = {.type = GSM_L1_PARAM_REQ, .param.timing_advance = 17};
	struct gsm_l1_msg channel = {.type = GSM_L1_DM_EST_REQ, .dm_est.tsc = 3,
	                             .dm_est.chan_nr = GSM_L1_CHAN_TCHH(1) | 5, .dm_est.tch_mode = 1};
	struct gsm_l1_msg release = {.type = GSM_L1_DM_REL_REQ};

	l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .dsp_ready = true};
	/* gsm48_rr_activate_channel sends PARAM before EST. */
	l1_sched_apply(&param);
	l1_sched_apply(&channel);
	assert(l1.dm_ta == 17);
	l1_tch_frame_start();
	assert(l1.tch_phase == 2 && ticks == L1HW_TPU_FRAME_TICKS + 5 * 1250);
	param.param.timing_advance = 0x7f;
	l1_sched_apply(&param);
	assert(l1.dm_ta == 17);
	param.param.timing_advance = 64;
	l1_sched_apply(&param);
	assert(l1.dm_ta == 17 && l1.ta_order == 64);
	l1_tx_frame(13 * 5 - 1);
	assert(l1.dm_ta == 63);
	l1.tx_dcch.active = l1.tx_acch.active = true;
	l1.tx_dcch.pending = l1.tx_dcch.queued = true;
	l1.tch_sacch_started = true;
	l1_sched_apply(&release);
	assert(!l1.tx_dcch.active && !l1.tx_acch.active);
	assert(!l1.tx_dcch.pending && !l1.tx_dcch.queued);
	assert(!l1.tch_sacch_started);
	/* A failed assignment restores the previous control channel immediately. */
	param.param.timing_advance = 11;
	l1_sched_apply(&param);
	channel.dm_est.chan_nr = 0x20;
	channel.dm_est.tch_mode = 0;
	l1_sched_apply(&channel);
	l1_tch_frame_start();
	assert(ticks == L1HW_TPU_FRAME_TICKS + 3 * 1250 && l1.fn == 1);
	assert(l1.dm && !l1.dm_tch && !l1.tch_phase && l1.dm_ta == 11 && !claims);
	l1_sched_apply(&release);
	assert(!l1.dm_ta);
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
	assert(primes == 1 && starts == 1 && mode == 1 && ticks == L1HW_TPU_FRAME_TICKS + 2 * 1250);
	ticks = 0;
	l1.tch_type = 2;
	l1.tch_restart = true;
	l1_tch_frame_start();
	assert(primes == 1 && starts == 2 && mode == 2 && !ticks && !l1.tch_restart);

	/* The request for TN5 has already replaced dm_tn when phase 3 runs. */
	l1_tch_release();
	l1.tch_again = true;
	l1.dm_tn = 5;
	l1_tch_frame_start();
	assert(ticks == L1HW_TPU_FRAME_TICKS + 6 * 1250 && l1.fn == 1);
	l1_tch_frame_start();
	assert(primes == 2 && starts == 3 && ticks == L1HW_TPU_FRAME_TICKS + 5 * 1250);
	l1_tch_release();
	l1.tch_again = true;
	l1.dm_tn = 1;
	l1_tch_release();
	l1_tch_frame_start();
	assert(ticks == L1HW_TPU_FRAME_TICKS + 3 * 1250 && !l1.dm_tch);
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
	assert(!claims && !l1.tch_again && ticks == L1HW_TPU_FRAME_TICKS + 7 * 1250);
	check_reassignment();
	return 0;
}
