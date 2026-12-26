/* SPDX-License-Identifier: MIT */
#include <assert.h>

#include <siegsm/port/l1hw.h>
#include "l1_internal.h"
#include <errno.h>
#include "fake_agc.h"
#include "fake_neighbour.h"

struct l1_sched_state l1;
static unsigned polls, writes, confirms, starts, staged, committed;
static bool granted;

bool l1_dsp_pdch_ul_selected(void) { return granted; }
static uint32_t ticks, expected = 3193, write_at = 3191;

void l1hw_dsp_staging_claim(void) {}
void l1hw_dsp_staging_release(void) {}
bool l1hw_dsp_staging_busy(void) { return false; }
void l1_cancel_rach(void) { assert(0); }
bool l1_dsp_pending(void) { return false; }
int l1_dsp_reply(void) { return 0; }
uint8_t l1_tx_pdch_pcl(uint8_t band, uint8_t tn) { (void)band; (void)tn; return 0; }
uint8_t l1_tx_pdch_c(void) { return 0xFF; }
void l1_tx_pdch_param(uint8_t pcl, uint8_t ta) { (void)pcl; (void)ta; assert(0); }
void l1_tx_pdch_power(const struct gsm_l1_pdch_power *orders) { (void)orders; assert(0); }
void l1_dsp_ptcch_burst(uint8_t bsic, bool wide) { (void)bsic; (void)wide; assert(0); }
void l1_dsp_ptcch_clear(void) { assert(0); }
bool l1_dsp_ptcch_octet(unsigned int index, uint8_t *octet) { (void)index; (void)octet; return false; }
uint8_t l1_tx_pdch_n_avg_i(void) { return 0; }
unsigned int l1_dsp_mon_next(void) { return 0; }
int16_t l1_dsp_camp_level(unsigned int region) { (void)region; return L1_LEVEL_NONE; }
void l1_win_interference(struct l1_win *w) { (void)w; }
void l1_packet_slots(unsigned int bank) { (void)bank; }
void l1_packet_monitor_start(void) {}
void l1_tx_pdch_block_level(const struct l1_burst *b) { (void)b; }
uint8_t l1_rxlev_of(int16_t level) { return level; }
void l1hw_tpu_frame_ticks(uint32_t n) { ticks = n; }
uint16_t l1hw_dsp_shared_get(unsigned int word) { (void)word; return 0; }
void l1hw_dsp_flags_clear(uint16_t flags) { (void)flags; assert(0); }

int l1_dsp_send(uint16_t id, const uint16_t *params, size_t n) {
	assert(id == L1_CMD_BB_OFF && !params && !n);
	return 0;
}

int l1_dsp_pdch(unsigned int tsc, unsigned int usf, uint32_t fn) {
	static const unsigned int expected_usf[] = {L1_PDCH_NO_USF, 0, 5, L1_PDCH_NO_USF};
	assert(starts < sizeof(expected_usf) / sizeof(expected_usf[0]));
	assert(!tsc && usf == expected_usf[starts] && l1_pdch_block_start(fn));
	starts++;
	return 0;
}

bool l1_dsp_pdch_dl(uint8_t block[GSM_L1_PDCH_MAX], uint8_t *len, bool *good, bool *data,
                    uint16_t *errors) {
	(void)block;
	(void)len;
	(void)good;
	(void)data;
	(void)errors;
	return false;
}

void l1_dsp_pdch_ul(const uint8_t *block, uint8_t len, bool control) {
	if (!block)
		return;
	if (!control) {
		assert(len == 23 && l1.pdch_tn == 2 && block[1] == 0x19);
		assert(l1.fn == 3222 || l1.fn == 3226 || l1.fn == 3230 || l1.fn == 3239);
		staged++;
		return;
	}
	assert(len == 23 && l1.pdch_tn == 7 && l1.fn == write_at);
	writes++;
}

bool l1_ring_put(struct l1_ring *ring, const struct gsm_l1_msg *m) {
	assert(ring == &l1.ind);
	if (m->type == GSM_L1_PDCH_RTS_IND && m->pdch_rts.fn == expected) {
		assert(m->pdch_rts.tn == 7);
		polls++;
	}
	if (m->type == GSM_L1_PDCH_UL_CONF) {
		if (m->pdch_conf.tn == 2) {
			assert(m->pdch_conf.fn == 3224 && m->pdch_conf.block[1] == 0x19);
			assert(l1.fn == 3237 && granted);
			committed++;
			return true;
		}
		assert(m->pdch_conf.tn == 7 && m->pdch_conf.fn == expected);
		confirms++;
	}
	return true;
}

static bool pending_data(void) {
	for (unsigned i = 0; i < L1_PDCH_TX_SLOTS; i++)
		if (l1.pdch_tx[i].slot.pending && !(l1.pdch_tx[i].slot.block[0] & 0xc0))
			return true;
	return false;
}

int main(void) {
	struct gsm_l1_msg cfg = {.type = GSM_L1_PDCH_REQ,
	        .pdch_req = {.tn = 7, .uplink = 1, .start_fn = UINT32_MAX}};
	struct gsm_l1_msg ack = {.type = GSM_L1_PDCH_UL_REQ,
	        .pdch_ul = {.tn = 7, .fn = 3193, .len = 23, .block = {0x40, 0x04}}};
	l1.dsp_ready = true;
	l1_pdch_reset();
	l1_pdch_apply(&cfg);
	for (l1.fn = 3160; l1.fn < 3220; l1.fn++) {
		if (l1.fn == 3183) {
			cfg.pdch_req.tn = 2;
			cfg.pdch_req.usf_assigned = true;
			cfg.pdch_req.usf = 0;
			cfg.pdch_req.start_fn = 3202;
			l1_pdch_apply(&cfg);
		}
		if (l1.fn == 3186) {
			assert(polls == 1);
			l1_pdch_apply(&ack);
		}
		l1_pdch_frame_start();
		l1_pdch_frame_step(l1.fn + 1);
		if (l1.fn >= 3183 && l1.fn <= 3197)
			assert(l1.pdch_tn == 7);
	}
	assert(writes == 1 && confirms == 1 && starts == 2);
	assert(l1.pdch_tn == 2 && ticks == L1HW_TPU_FRAME_TICKS + 2500);
	assert(l1.pdch_stat.tx_late == 0);

	/* An unchanged assignment does not restart the channel. A new
	 * USF takes effect before the first data request on this slot. */
	cfg.pdch_req.start_fn = UINT32_MAX;
	l1_pdch_apply(&cfg);
	/* The DSP declines the first two candidates, including a block after
	 * the idle frame. Retain the data and confirm only its granted retry. */
	struct gsm_l1_msg data = {.type = GSM_L1_PDCH_UL_REQ,
	        .pdch_ul = {.tn = 2, .fn = 3224, .len = 23, .block = {0, 0x19}}};
	l1_pdch_apply(&data);
	for (; l1.fn < 3238; l1.fn++) {
		granted = l1.fn >= 3230;
		l1_pdch_frame_start();
		l1_pdch_frame_step(l1.fn + 1);
		if (!granted)
			assert(l1.pdch_stat.tx == 1 && !committed);
	}
	assert(staged == 3 && l1.pdch_stat.tx_staged == staged && committed == 1 && l1.pdch_stat.tx == 2);
	assert(starts == 2);
	/* Denied data belongs to this allocation only. Preserve it when
	 * the same configuration is repeated, drop it on replacement. */
	data.pdch_ul.fn = 3241;
	granted = false;
	l1_pdch_apply(&data);
	for (; l1.fn <= 3239; l1.fn++) {
		l1_pdch_frame_start();
		l1_pdch_frame_step(l1.fn + 1);
	}
	assert(staged == 4 && committed == 1);
	l1_pdch_apply(&cfg);
	assert(pending_data());
	cfg.pdch_req.usf = 5;
	l1_pdch_apply(&cfg);
	assert(!pending_data());
	for (; l1.fn < 3243; l1.fn++)
		l1_pdch_frame_start();
	assert(starts == 3 && l1.pdch_dsp_usf == 5);

	/* A replacement can reuse both the USF and the slot. A downlink
	 * allocation outliving the uplink still accepts its control replies. */
	data.pdch_ul.fn = 3250;
	l1_pdch_apply(&data);
	assert(pending_data());
	cfg.pdch_req.ul_ref++;
	l1_pdch_apply(&cfg);
	assert(!pending_data());
	l1_pdch_apply(&data);
	assert(pending_data());
	cfg.pdch_req.usf_assigned = false;
	l1_pdch_apply(&cfg);
	assert(!pending_data());
	l1_pdch_apply(&data);
	assert(!pending_data() && l1.pdch_stat.tx_late == 1);
	cfg.pdch_req.usf_assigned = true;

	/* A release before the starting frame cancels the queued slot. */
	cfg.pdch_req.tn = 4;
	cfg.pdch_req.start_fn = 3263;
	l1_pdch_apply(&cfg);
	cfg.pdch_req.tn = GSM_L1_PDCH_NONE;
	l1_pdch_apply(&cfg);
	for (; l1.fn < 3270; l1.fn++)
		l1_pdch_frame_start();
	assert(starts == 3 && l1.pdch_tn == GSM_L1_PDCH_NONE);

	/* Layer 23 requests FN 0 while the TPU is still in the preceding hyperframe. */
	const uint32_t wrap = GSM_L1_HYPERFRAME;
	expected = ack.pdch_ul.fn = 0;
	write_at = wrap - 2;
	cfg.pdch_req.tn = 7;
	cfg.pdch_req.usf_assigned = false;
	cfg.pdch_req.start_fn = UINT32_MAX;
	l1.fn = wrap - 32;
	l1_pdch_apply(&cfg);
	for (; l1.fn < wrap + 9; l1.fn++) {
		if (l1.fn == wrap - 7) {
			assert(polls == 2);
			/* A control block already requested survives withdrawal. */
			cfg.pdch_req.usf_assigned = true;
			l1_pdch_apply(&cfg);
			l1_pdch_apply(&ack);
			cfg.pdch_req.usf_assigned = false;
			l1_pdch_apply(&cfg);
		}
		l1_pdch_frame_start();
		l1_pdch_frame_step(l1.fn + 1);
	}
	assert(writes == 2 && confirms == 2 && l1.pdch_stat.tx_late == 1);
	assert(l1_pdch_local_fn(wrap + 4, wrap - 5) == wrap - 5);
	return 0;
}
