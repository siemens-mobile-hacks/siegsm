/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>

#include <siegsm/port/l1hw.h>
#include "l1_internal.h"
#include <errno.h>
#include "fake_agc.h"
#include "fake_neighbour.h"
#include "l1_level.h"

/* Link the production request dispatch without emulating unrelated hardware. */
void l1_dsp_rach_words(uint8_t ra, uint8_t bsic) { (void)ra; (void)bsic; assert(0); }
void l1_dsp_rearm_modulator(unsigned int band) { (void)band; assert(0); }
uint16_t l1_afc_handover_start(uint8_t band) { (void)band; assert(0); }
uint16_t l1_afc_handover_return(void) { assert(0); }
void l1_cancel_rach(void) {}
void l1_clear_neighbours(void) {}
void l1_pdch_reset(void) { assert(0); }
void l1_flush_scan(void) { assert(0); }
void l1_sched_scan_start(void) { assert(0); }
void l1_dsp_mon_index(unsigned int index) { (void)index; assert(l1_agc_on()); }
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
void l1_sync_burst(enum l1_sync_use use) { (void)use; }
void l1_timing_channel_restart(void) {}
bool l1hw_dsp_hung(void) { return false; }
bool l1_layer3_dead(void) { return false; }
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

static uint16_t facch_present, level_word, burst_quality, receive_gain;
static uint16_t dtx_skip, dtx_used;
static unsigned int sent_bursts, dtx_orders, dtx_param;

uint16_t l1hw_dsp_shared_get(unsigned int word) {
	if (word == 0x8Au)
		return level_word;
	if (word == 0x8Fu)
		return burst_quality;
	if (word == 0x18Au)
		return dtx_skip;
	if (word == 0x18Bu)
		return dtx_used;
	if (fake_agc_on) /* check_levels() runs whole frames */
		return 0;
	assert(word == L1_W_TCH_FACCH_PRESENT);
	return facch_present;
}

void l1hw_dsp_shared_set(unsigned int word, uint16_t value) {
	assert(word == 0x8Au || fake_agc_on);
	if (word == 0x8Au)
		level_word = value;
}

volatile bool l1_tx_allowed;
/* Asked once for each transmit window. */
bool l1hw_antenna_detect(void) { sent_bursts++; return false; }
bool l1hw_tx_second_set(void) { return false; }
void l1_read_burst_level(void) {}
struct l1_win *l1_win_begin(void) { return NULL; }
void l1_win_frame(struct l1_win *w) { (void)w; }
void l1_win_rx(struct l1_win *w) { (void)w; }
void l1_win_tx(struct l1_win *w, bool high, unsigned int ta, bool normal) { (void)w; (void)high; (void)ta; (void)normal; }
void l1_win_monitor(struct l1_win *w) { (void)w; }
void l1_win_close(struct l1_win *w) { (void)w; }
void l1_publish(unsigned int bank, const struct l1_win *w) { (void)bank; (void)w; }
void l1_read_monitors(const struct l1_mon_hist *h) { (void)h; }
bool l1_cipher_poll(void) { return true; }
int l1_dsp_tch_dl(uint8_t b[GSM_L1_BLOCK_BYTES], bool facch, uint16_t *errors) { (void)b; (void)facch; (void)errors; return 0; }
void l1_slots_receive(unsigned int bank, struct gsm_l1_channel c, uint16_t state) { (void)bank; (void)c; receive_gain = state; }
void l1_slots_transmit(unsigned int bank, struct gsm_l1_channel c) { (void)bank; (void)c; }
void l1_dedicated_slots(unsigned int bank, bool transmitting) { (void)bank; (void)transmitting; }

static unsigned int ticks, starts, idles, claims, mode, primes;
static uint32_t first_tch_fn;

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
	if (id == L1_CMD_DTX_ON) {
		assert(n == 1);
		dtx_param = params[0];
		dtx_orders++;
		return 0;
	}
	assert((id == L1_CMD_IDLE || id == L1_CMD_BB_OFF) && !params && !n);
	if (id == L1_CMD_IDLE)
		idles++;
	return 0;
}

int l1_dsp_tch26(unsigned int tn, unsigned int tsc, uint32_t fn, uint8_t type, uint8_t sub) {
	assert(sub == (type == 9 ? (l1.dm_chan_nr >> 3) & 1u : 0u));
	assert(claims && tn == l1.dm_tn && tsc == 3);
	first_tch_fn = fn;
	assert(fn == l1.fn + 1u + (tn < l1.frame_tn));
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

/* TS 45.008 8.3: the bursts always sent, of the SACCH and the SID frame. */
static bool subset(uint32_t fn, bool half, unsigned int phase) {
	unsigned int f = fn % 104;

	return l1_sacch_age(fn, phase) % 26 == 0 ||
	       (half ? (phase & 1u ? f % 52 >= 14 && f % 52 <= 20 : f % 52 <= 6) : f >= 52 && f <= 59);
}

/* A call with DTX: the bursts of the subset (TS 45.008 8.3) at -60 dBm, the others that were sent at
 * -80 and those that weren't at -100 with no quality. */
static void check_levels(uint8_t nr, uint16_t arfcn, int want) {
	unsigned int tn = nr & 7u, phase = gsm_l1_tch_phase(nr, tn);
	bool half = gsm_l1_half_rate(nr);

	l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .dsp_ready = true, .dm = true,
	                             .dm_tch = true, .dm_tn = tn, .dm_chan_nr = nr, .tch_phase = 2,
	                             .cell = {GSM_L1_BAND_GSM900, 30}, .dm_carrier = {GSM_L1_BAND_GSM900, arfcn}};
	fake_agc_on = true;
	l1_call_gain_start(l1.dm_carrier);
	receive_gain = l1_call_gain(l1.dm_carrier);
	for (l1.fn = 2080 + 13 * phase; l1.fn <= 2080 + 13 * phase + 208; l1.fn++, l1.frames++) {
		unsigned int f = l1.fn % 104, age = l1_sacch_age(l1.fn, phase) % 26;
		bool sub = subset(l1.fn, half, phase), sent = f % 3 == 0;

		/* The idle frame and the other subchannel's hold no burst of ours. */
		if ((!half && age == 13) || !l1_tch_burst(l1.fn, nr))
			sub = sent = false;
		burst_quality = sub || sent ? 30000 : 100;
		level_word = (uint16_t)(fake_level(sub ? 480 : sent ? 640 : 800, receive_gain) * 4);
		if (!sub && !sent && arfcn == 30)
			level_word = (uint16_t)(fake_level(640, receive_gain) * 4);
		if (!half && age == 13) { /* the idle frame: someone else's, loud and clear */
			burst_quality = 30000;
			level_word = (uint16_t)(fake_level(100, receive_gain) * 4);
		}
		(void)l1_tch_frame_step(0);
	}
	if (gsm_l1_tch_rxlev() >> 8 != 50)
		fprintf(stderr, "nr %#x arfcn %u: %#x\n", nr, arfcn, gsm_l1_tch_rxlev());
	assert((gsm_l1_tch_rxlev() >> 8) == 50);
	assert((gsm_l1_tch_rxlev() & 63) >= (want & 63) && (gsm_l1_tch_rxlev() & 63) <= want >> 8);

	/* Speech at -80 dBm, a pause in which only the subset is sent, speech again. Off the BCCH carrier
	 * the noise of the pause (-110 dBm) leaves the gain alone (EL71 A0BAE12E); on it every burst is
	 * sent, so a weak one counts whatever its quality. */
	enum { PAUSE = 208, SPEECH = 520, END = 728 };
	uint16_t settled = 0;
	bool moved = false;
	for (unsigned int k = 0; k < END; k++, l1.fn++, l1.frames++) {
		bool own = l1_tch_burst(l1.fn, nr) && (half || l1_sacch_age(l1.fn, phase) % 26 != 13);
		bool sent = own && (k < PAUSE || k >= SPEECH || subset(l1.fn, half, phase));

		burst_quality = sent ? 30000 : 100;
		level_word = (uint16_t)(fake_level(sent ? 640 : 880, receive_gain) * 4);
		if (k == PAUSE)
			settled = l1_call_gain(l1.dm_carrier);
		(void)l1_tch_frame_step(0);
		moved |= k >= PAUSE && l1_call_gain(l1.dm_carrier) != settled;
	}
	assert(moved == (arfcn == 30));
	fake_agc_on = false;
}

/* A channel on two carriers, the cell's at -50 dBm and the other lowered to -80: with PWRC only the
 * other is reported, but the gain follows both. */
static int hopping_level(bool pwrc, unsigned count) {
	l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .dsp_ready = true, .dm = true,
	                             .dm_tch = true, .dm_chan_nr = GSM_L1_CHAN_TCHF, .tch_phase = 2,
	                             .cell = {GSM_L1_BAND_GSM900, 30},
	                             .dedicated = {.count = count, .ma = {30, 62}, .carrier = {GSM_L1_BAND_GSM900, 0}}};
	uint8_t si6[GSM_L1_BLOCK_BYTES] = {0, 0, 3, 3, 0x2D, 6, 0x1E, [14] = pwrc ? 0x40 : 0};

	l1_sacch_options(si6);
	assert(l1.pwrc == pwrc);
	si6[14] ^= 0x40;
	si6[6] = 0x1D; /* an SI5 has no cell options */
	l1_sacch_options(si6);
	assert(l1.pwrc == pwrc);

	fake_agc_on = true;
	burst_quality = 30000;
	l1_call_gain_start(l1.cell);
	fake_measured.n = 0;
	for (l1.fn = 2080; l1.fn <= 2288; l1.fn++, l1.frames++) {
		l1.dm_carrier = l1_assigned_carrier(&l1.dedicated, l1.cell, l1.fn);
		level_word = (uint16_t)(fake_level(l1.dm_carrier.arfcn == 30 ? 400 : 640, l1_call_gain(l1.dm_carrier)) * 4);
		l1.dm_carrier = l1_assigned_carrier(&l1.dedicated, l1.cell, l1.fn + 1u);
		(void)l1_tch_frame_step(0);
	}
	fake_agc_on = false;
	assert(fake_measured.n && fake_measured.c.arfcn == 30);
	return gsm_l1_tch_rxlev();
}

static void check_pwrc(void) {
	assert(hopping_level(true, 2) == (30 | 30 << 8));
	assert((hopping_level(false, 2) & 63) == 45 && gsm_l1_tch_rxlev() >> 8 > 40);
	assert(hopping_level(true, 1) == (60 | 60 << 8)); /* one carrier: nothing to leave out */
}

/* Bursts sent in a multiframe of a silent call, the cell's DTX indicator (SI6 bits 8, 6, 5) given. */
static unsigned int silent_multiframe(uint8_t nr, uint8_t options, bool silent) {
	unsigned int phase = gsm_l1_tch_phase(nr, nr & 7u);
	uint8_t si6[GSM_L1_BLOCK_BYTES] = {0, 0, 3, 3, 0x2D, 6, 0x1E, [14] = options};

	l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .dsp_ready = true, .dm = true,
	                             .dm_tch = true, .dm_tn = nr & 7u, .dm_chan_nr = nr, .tch_phase = 2,
	                             .cell = {GSM_L1_BAND_GSM900, 30}, .dm_carrier = {GSM_L1_BAND_GSM900, 30}};
	fake_agc_on = true;
	l1_call_gain_start(l1.dm_carrier);
	l1_sacch_options(si6);
	dtx_skip = silent;
	dtx_used = 1;
	sent_bursts = dtx_orders = 0;
	for (l1.fn = 2079 + 13 * phase; l1.fn < 2079 + 13 * phase + 104; l1.fn++, l1.frames++) {
		unsigned int before = sent_bursts;

		(void)l1_tch_frame_step(0);
		if (subset(l1.fn + 1u, gsm_l1_half_rate(nr), phase) && l1_tch_burst(l1.fn + 1u, nr))
			assert(sent_bursts == before + 1u);
	}
	fake_agc_on = false;
	return sent_bursts;
}

/* TS 44.018 table 10.5.2.3a.2 for bits 8, 6, 5; the stock's count of bursts it may leave out
 * (schedules A0C80D12, A0C809D2, A0C80B72). */
static void check_dtx(void) {
	static const bool full[] = {1, 1, 0, 1, 1, 1, 0, 1}, half[] = {0, 0, 0, 1, 1, 1, 1, 1};

	for (unsigned int i = 0; i < 8; i++) {
		uint8_t options = (uint8_t)((i & 4u) << 5 | (i & 3u) << 4);

		for (unsigned int tn = 0; tn < 8; tn++) {
			for (unsigned int kind = 0; kind < 3; kind++) {
				uint8_t nr = (uint8_t)((kind ? GSM_L1_CHAN_TCHH(kind - 1u) : GSM_L1_CHAN_TCHF) | tn);
				bool allowed = kind ? half[i] : full[i];
				unsigned int speech = silent_multiframe(nr, options, false);
				unsigned int silence;

				assert(l1.tch_stat.dtx == 0 && dtx_orders == allowed && (!allowed || dtx_param == 1));
				assert(l1_tch_dtx_used() == allowed);
				silence = silent_multiframe(nr, options, true);
				if (allowed)
					assert(l1.tch_stat.dtx == (kind ? 40 : 88) && silence + l1.tch_stat.dtx == speech);
				else
					assert(silence == speech);
			}
		}
	}
	/* The cell takes it back in the call. */
	(void)silent_multiframe(GSM_L1_CHAN_TCHF, 0, true);
	uint8_t report[GSM_L1_BLOCK_BYTES] = {0, 0, 1, 3, 0x49, 6, 0x15, 0x92}, other[GSM_L1_BLOCK_BYTES] = {0, 0, 1, 3, 0x49, 6, 0x16, 0x92};

	l1_tx_sacch_header(report);
	l1_tx_sacch_header(other);
	assert(report[7] == 0xD2 && other[7] == 0x92);
	uint8_t si6[GSM_L1_BLOCK_BYTES] = {0, 0, 3, 3, 0x2D, 6, 0x1E, [14] = 0x20};

	l1_sacch_options(si6);
	fake_agc_on = true;
	(void)l1_tch_frame_step(0);
	assert(dtx_orders == 2 && dtx_param == 0 && !l1_tch_dtx_used());
	l1_tx_sacch_header(report);
	assert(report[7] == 0x92);
	/* The BCCH's options speak for the full rate only: their bit 8 is something else. */
	l1_cell_options(0x80, false);
	assert(l1.dtx_full && !l1.dtx_half);
	l1_cell_options(0xA0, false);
	assert(!l1.dtx_full && !l1.dtx_half);
	fake_agc_on = false;
	dtx_skip = dtx_used = 0;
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

/* A real E71 assignment was 0x69 (SDCCH/8, subchannel 5, TN1). Frame
 * positions alone cannot distinguish it from the same subchannel on TN0. */
static void check_control_slots(void) {
	struct gsm_l1_msg channel = {.type = GSM_L1_DM_EST_REQ, .dm_est.tsc = 2};
	struct gsm_l1_msg release = {.type = GSM_L1_DM_REL_REQ};

	for (unsigned int a = 0; a < 8; a++) {
		for (unsigned int b = 0; b < 8; b++) {
			l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .dsp_ready = true};
			channel.dm_est.chan_nr = 0x68 | a;
			ticks = 0;
			l1_sched_apply(&channel);
			l1_tch_frame_start();
			assert(l1.dm_sdcch8 && l1.dm_sub == 5 && l1.frame_tn == a);
			assert(ticks == (a ? L1HW_TPU_FRAME_TICKS + 1250 * a : 0));
			ticks = 0;
			l1_tch_frame_start();
			assert(!ticks);
			channel.dm_est.chan_nr = 0x48 | b;
			l1_sched_apply(&channel);
			l1_tch_frame_start();
			assert(l1.frame_tn == b && l1.fn == (b < a));
			assert(ticks == (a == b ? 0 : L1HW_TPU_FRAME_TICKS + 1250 * ((b + 8 - a) % 8)));
			ticks = 0;
			l1_sched_apply(&release);
			l1_tch_frame_start();
			assert(!l1.frame_tn && l1.fn == (unsigned int)(b < a) + (b != 0));
			assert(ticks == (b ? L1HW_TPU_FRAME_TICKS + 1250 * (8 - b) : 0));
		}
	}
}

static void check_slot_change(void) {
	struct gsm_l1_msg channel = {.type = GSM_L1_DM_EST_REQ, .dm_est = {.chan_nr = 0x45, .tsc = 3}};

	l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .dsp_ready = true};
	l1_sched_apply(&channel);
	l1_tch_frame_start();
	assert(ticks == 16250 && l1.frame_tn == 5);
	/* TN5 to TN2 crosses TN0. The DSP must be told FN+2. */
	l1.fn = 100;
	channel.dm_est.chan_nr = GSM_L1_CHAN_TCHF | 2;
	channel.dm_est.tch_mode = 1;
	l1_sched_apply(&channel);
	l1_tch_frame_start();
	assert(first_tch_fn == 102 && l1.fn == 101 && l1.frame_tn == 2 && ticks == 16250);
	/* Fall back directly to control on TN5, then leave the camp. */
	channel.dm_est.chan_nr = 0x45;
	channel.dm_est.tch_mode = 0;
	l1_sched_apply(&channel);
	l1_tch_frame_start();
	assert(!claims && l1.fn == 101 && l1.frame_tn == 5 && ticks == 13750);
	l1_tch_off();
	assert(l1.fn == 102 && !l1.frame_tn && ticks == 13750);
}

int main(void) {
	check_control_slots();
	check_quality();
	check_half();
	for (unsigned int tn = 0; tn < 8; tn++) {
		/* Full rate: 12 bursts at 50 and 88 at 30, 32 on the mean; off the BCCH carrier only a
		 * third of the 88. Half rate: 12 and 40. */
		check_levels(GSM_L1_CHAN_TCHF | tn, 30, 31 | 33 << 8);
		check_levels(GSM_L1_CHAN_TCHF | tn, 62, 33 | 37 << 8);
		check_levels(GSM_L1_CHAN_TCHH(0) | tn, 62, 33 | 43 << 8);
		check_levels(GSM_L1_CHAN_TCHH(1) | tn, 62, 33 | 43 << 8);
	}
	check_pwrc();
	check_dtx();
	l1 = (struct l1_sched_state){0};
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
	check_slot_change();
	return 0;
}
