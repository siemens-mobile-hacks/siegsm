/* SPDX-License-Identifier: MIT */
/*
 * GSM layer 1's thread side (platform/gsm_l1.h): the session's start and end, the request queue
 * to the frame scheduler and the indications from it.
 */
#include <errno.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include <siegsm/port/log.h>
#include <siegsm/port/os.h>

#include <siegsm/sim.h>

#include "l1_afc.h"
#include "l1_internal.h"

#define L1_IND_DEPTH 64u
#define BATTERY_US   10000000u /* the transmit power's battery reading, every 10 s */
/* The board temperature, every 30 s: the stock's AMC cycle (doc/hw/battery.md fact 31). */
#define TEMPERATURE_US 30000000u
#define FINISH_FRAMES  5u
#define CHANNEL_END_US 250000u /* thirty frames and the DSP's answer */

static struct {
	bool up;
	gsm_l1_indication_t cb;
	void *ctx;
	siegsm_sem_t wake;
	struct gsm_l1_msg req_slot[GSM_L1_QUEUE_DEPTH];
	struct gsm_l1_msg ind_slot[L1_IND_DEPTH];
	uint64_t battery_at; /* the next battery reading */
	uint64_t temperature_at;
} api;

int gsm_l1_start(gsm_l1_indication_t cb, void *ctx) {
	int ret;

	if (api.up)
		return -EBUSY;
	if (!cb)
		return -EINVAL;
	memset(&l1, 0, sizeof(l1));
	api.cb = cb;
	api.ctx = ctx;
	siegsm_sem_init(&api.wake, 0);
	l1.req.slot = api.req_slot;
	l1.req.size = GSM_L1_QUEUE_DEPTH;
	l1.req.head = l1.req.tail = 0;
	l1.ind.slot = api.ind_slot;
	l1.ind.size = L1_IND_DEPTH;
	l1.ind.head = l1.ind.tail = 0;
	l1.wake = &api.wake;
	api.battery_at = 0;
	api.temperature_at = 0;

	ret = l1hw_dsp_init();
	if (ret < 0)
		goto fail;
	/* The modulator's symbol rate needs the PLL in the mixed-signal domain. */
	l1hw_clock_ms_pll(true);
	ret = l1_dsp_setup();
	if (ret < 0)
		goto fail;
	ret = l1_sched_start();
	if (ret < 0)
		goto fail_dsp;
	api.up = true;
	return 0;
fail_dsp:
	l1_dsp_release();
fail:
	l1hw_clock_ms_pll(false);
	siegsm_sem_destroy(&api.wake);
	l1.wake = NULL;
	return ret;
}

/* Ends the running channel as a RESET_REQ does, after a block: BB_OFF during one crashes the DSP
 * (gsm-l1-dsp.md fact 30), which then takes no command. The reset needs at most thirty
 * frames. */
static void end_channel(void) {
	const struct gsm_l1_msg reset = {.type = GSM_L1_RESET_REQ};
	uint64_t deadline = siegsm_time_us() + CHANNEL_END_US;

	if (l1.mode != L1_MODE_CAMP || !l1_ring_put(&l1.req, &reset))
		return;
	while ((l1.mode == L1_MODE_CAMP || l1.reset_wait) && siegsm_time_us() < deadline)
		(void)siegsm_sem_timedwait(&api.wake, 5);
}

/* The DSP carries BB_OFF out at its next frame tasks; stopping the frames before then crashes it. */
static void finish_frames(void) {
	uint64_t deadline = siegsm_time_us() + 2u * FINISH_FRAMES * 4615u;
	uint32_t from = l1.frames;

	while (l1.mode != L1_MODE_OFF && l1.frames - from < FINISH_FRAMES && siegsm_time_us() < deadline)
		(void)siegsm_sem_timedwait(&api.wake, 5);
}

void gsm_l1_stop(void) {
	if (!api.up)
		return;
	api.up = false;
	end_channel();
	finish_frames();
	l1_sched_stop();
	l1_tch_xram_release();
	l1_pdch_staging_release();
	l1_dsp_sleep();
	l1_dsp_release();
	l1hw_clock_ms_pll(false);
	siegsm_sem_destroy(&api.wake);
	memset(&l1, 0, sizeof(l1));
}

static bool valid_assignment(const struct gsm_l1_assignment *a) {
	if (!a->count)
		return !a->fixed || gsm_l1_pm_channel(&a->carrier);
	if (a->fixed || a->count > 64 || a->hsn > 63 || a->maio >= a->count)
		return false;
	for (unsigned int i = 0; i < a->count; i++) {
		struct gsm_l1_channel c = {a->carrier.band, a->ma[i]};
		if (!gsm_l1_pm_channel(&c))
			return false;
	}
	return true;
}

int gsm_l1_request(const struct gsm_l1_msg *req) {
	if (!api.up)
		return -ENOTCONN;
	if ((req->type == GSM_L1_DM_EST_REQ && !valid_assignment(&req->dm_est.assignment)) ||
	    (req->type == GSM_L1_DM_FREQ_REQ &&
	     (req->dm_freq.fn >= 42432u || !valid_assignment(&req->dm_freq.assignment))) ||
	    (req->type == GSM_L1_PDCH_REQ && !valid_assignment(&req->pdch_req.assignment)))
		return -EINVAL;
	if (req->type == GSM_L1_HANDOVER_REQ && req->handover.step == GSM_L1_HANDOVER_SYNC &&
	    !gsm_l1_pm_channel(&req->handover.cell))
		return -EINVAL;
	if (req->type == GSM_L1_TCH_MODE_REQ && !gsm_l1_tch_type(req->tch_mode))
		return -ENOTSUP;
	if (req->type == GSM_L1_DM_EST_REQ && gsm_l1_traffic(req->dm_est.chan_nr) &&
	    !gsm_l1_channel_type(req->dm_est.chan_nr, req->dm_est.tch_mode))
		return -ENOTSUP;
	switch (req->type) {
		case GSM_L1_RACH_REQ:
		case GSM_L1_DM_EST_REQ:
		case GSM_L1_DM_FREQ_REQ:
		case GSM_L1_TCH_MODE_REQ:
		case GSM_L1_DATA_REQ:
		case GSM_L1_PDCH_REQ:
		case GSM_L1_PDCH_UL_REQ:
		case GSM_L1_HANDOVER_REQ:
			if (!l1_tx_allowed)
				return -EPERM;
			return l1_ring_put(&l1.req, req) ? 0 : -ENOBUFS;
		case GSM_L1_FBSB_REQ:
			if (!req->fbsb_req.probe_token)
				l1_afc_update();
			return l1_ring_put(&l1.req, req) ? 0 : -ENOBUFS;
		case GSM_L1_RESET_REQ:
		case GSM_L1_PM_REQ:
		case GSM_L1_CBCH_REQ:
		case GSM_L1_CCCH_MODE_REQ:
		case GSM_L1_DM_REL_REQ:
		case GSM_L1_PARAM_REQ:
		case GSM_L1_PDCH_PARAM_REQ:
		case GSM_L1_CRYPTO_REQ:
		case GSM_L1_NEIGH_PM_REQ:
			return l1_ring_put(&l1.req, req) ? 0 : -ENOBUFS;
		default:
			return -EINVAL;
	}
}

bool gsm_l1_pm_channel(const struct gsm_l1_channel *c) {
	return c->band < L1HW_RF_BANDS && l1hw_rf_index(c->band, c->arfcn) != L1HW_RF_CHANNELS;
}

unsigned int gsm_l1_work(unsigned timeout_ms) {
	struct gsm_l1_msg m;
	uint64_t deadline = siegsm_time_us() + (uint64_t)timeout_ms * 1000u;
	unsigned int n = 0;

	if (!api.up)
		return 0;
	if (siegsm_time_us() >= api.battery_at) {
		int mv;

		api.battery_at = siegsm_time_us() + BATTERY_US;
		if (l1hw_battery_mv(&mv) == 0)
			l1_tx_battery(mv);
	}
	if (siegsm_time_us() >= api.temperature_at) {
		int dk = 0;

		api.temperature_at = siegsm_time_us() + TEMPERATURE_US;
		int err = l1hw_temperature_dk(&dk);

		if (err == 0)
			l1_agc_temperature(dk);
		l1_tx_temperature(err, dk);
		l1_afc_temperature(err, dk);
	}
	l1_subrange_save();
	l1_afc_learn_save_now();
	while (!l1_ring_get(&l1.ind, &m)) {
		uint64_t now = siegsm_time_us();

		if (now >= deadline ||
		    !siegsm_sem_timedwait(&api.wake, (uint32_t)((deadline - now) / 1000u)))
			return 0;
	}
	do {
		api.cb(api.ctx, &m);
		n++;
	} while (l1_ring_get(&l1.ind, &m));
	return n;
}

bool gsm_l1_fbsb_trace(unsigned int attempt, struct gsm_l1_fbsb_trace *out) {
	bool done = attempt < l1.fc_tries;
	bool running = attempt == l1.fc_tries && l1.fbsb_trace[attempt].outcome != 0xFF;

	if (!done && !running)
		return false;
	*out = l1.fbsb_trace[attempt];
	return true;
}

volatile bool l1_tx_allowed = !GSM_L1_RECEIVE_ONLY;

int gsm_l1_transmit_check(unsigned int *block_id) {
	return l1_tx_check(block_id);
}

int gsm_l1_set_transmit(bool on) {
	unsigned int block;
	int ret = on ? l1_tx_check(&block) : 0;

	if (ret == 0)
		l1_tx_allowed = on;
	return ret;
}

bool gsm_l1_transmit_on(void) {
	return l1_tx_allowed;
}

void gsm_l1_first_late_mid(uint16_t *tick, uint16_t *scheduled) {
	l1hw_tpu_first_late_mid(tick, scheduled);
}

void gsm_l1_late_counts(uint32_t *frame, uint32_t *mid, uint32_t *commit) {
	l1hw_tpu_late_counts(frame, mid, commit);
}

void gsm_l1_rx_info(struct gsm_l1_rx_info *out) {
	out->cal = l1_agc_status(&out->cal_block);
	out->afc = l1.afc;
	out->cell_gain = l1_agc_gain(l1.cell);
	out->rxlev = l1.rxlev;
	out->tx_power = l1.tx_level;
	out->tx_ta = l1.dm_ta;
	l1_tx_temp_info(&out->temp_dk, &out->temp_state, &out->temp_status);
	l1_afc_info(&out->afc_dc, &out->afc_correction, &out->afc_status, &out->afc_mode);
	out->afc_trial = l1_afc_trial_get();
}

_Static_assert(GSM_L1_SUBRANGE_OFF == (int)L1_SUBRANGE_OFF &&
               GSM_L1_SUBRANGE_NO_CURVE == (int)L1_SUBRANGE_NO_CURVE, "sub-range statuses");

void gsm_l1_subrange(struct gsm_l1_subrange_info *out) {
	l1_subrange_info(out);
}

int gsm_l1_subrange_step(int dir) {
	return l1_subrange_step(dir);
}

int gsm_l1_afc_learn(void) {
	return l1_afc_learn_request();
}

void gsm_l1_afc_track(struct gsm_l1_afc_track_info *out) {
	l1_afc_track_info(out);
}

void gsm_l1_afc_trial(int32_t offset) {
	l1_afc_trial(offset);
	l1_afc_update();
}

const char *gsm_l1_subrange_name(uint8_t status) {
	static const char *const names[] = {
	        [L1_SUBRANGE_OK] = "ok",
	        [L1_SUBRANGE_OFF] = "not this transceiver",
	        [L1_SUBRANGE_NO_STEP] = "EELITE 307 missing or refused",
	        [L1_SUBRANGE_NO_RANGE] = "EEFULL 5436 missing or refused",
	        [L1_SUBRANGE_NO_CURVE] = "EELITE 306 missing or refused",
	};

	return status < L1_SUBRANGE_STATUSES && names[status] ? names[status] : "?";
}

const char *gsm_l1_afc_name(uint8_t status) {
	static const char *const names[] = {
	        [L1_AFC_OK] = "ok",
	        [L1_AFC_NOT_READ] = "not read yet",
	        [L1_AFC_NO_MODEL] = "no EEFULL 5439, start kept at 4800",
	        [L1_AFC_BAD_MODEL] = "EEFULL 5439 refused, start kept at 4800",
	        [L1_AFC_BAD_STATE] = "EEFULL 5437 refused, start kept at 4800",
	        [L1_AFC_NO_CURVE] = "no EELITE 306, start kept at 4800",
	        [L1_AFC_BAD_CURVE] = "EELITE 306 refused, start kept at 4800",
	        [L1_AFC_FALLING] = "EELITE 306 falls (not known), start kept at 4800",
	        [L1_AFC_NO_TEMP] = "no VCXO temperature, start kept at 4800",
	};

	return status < sizeof(names) / sizeof(names[0]) ? names[status] : "?";
}

const char *gsm_l1_temp_name(uint8_t status) {
	static const char *const names[] = {
	        [GSM_L1_TEMP_OK] = "ok",
	        [GSM_L1_TEMP_NOT_READ] = "not read yet",
	        [GSM_L1_TEMP_NO_CAL] = "no EELITE 67 type 3, state held at 0",
	        [GSM_L1_TEMP_NO_TABLE] = "no NTC table, state held at 0",
	        [GSM_L1_TEMP_BAD_THRESH] = "EELITE 15 refused, state held at 0",
	        [GSM_L1_TEMP_ADC] = "ADC failed, state held at 0",
	};

	return status < sizeof(names) / sizeof(names[0]) ? names[status] : "?";
}

void gsm_l1_pdch_trace(struct gsm_l1_pdch_trace *out) {
	*out = l1.pdch_stat;
	out->uplink = l1.pdch_ul;
	out->rach_fn = l1.rach_fn;
}

void gsm_l1_tch_trace(struct gsm_l1_tch_trace *out) {
	*out = (struct gsm_l1_tch_trace){.facch_tx = l1.tch_stat.facch_tx, .facch_rx = l1.tch_stat.facch_rx,
	                                 .sacch_tx = l1.tch_stat.sacch_tx, .sacch_rx = l1.tch_stat.sacch_rx,
	                                 .bad = l1.tch_stat.bad, .fn = l1.tch_stat.fn, .tn = l1.dm_tn,
	                                 .first_bad = l1.tch_stat.first_bad,
	                                 .last_bad = l1.tch_stat.last_bad,
	                                 .first_errors = l1.tch_stat.first_errors,
	                                 .last_quality = l1.tch_stat.last_quality,
	                                 .periods = l1.tch_stat.periods, .ta = l1.tch_stat.ta,
	                                 .dtx = l1.tch_stat.dtx};
}

/* The SIM commands that only read (receive only, gsm_l1.h). */
static bool sim_reads(uint8_t ins) {
	static const uint8_t READS[] = {0xA4, 0xF2, 0xB0, 0xB2, 0xA2, 0xC0, 0x20};

	for (unsigned int i = 0; i < sizeof(READS); i++)
		if (READS[i] == ins)
			return true;
	return false;
}

/* GSM 11.11 9.4.6 "technical problem with no diagnostic given": what layer23 gets for a card
 * that doesn't answer. It ends the job with an error, so layer23 gives the card up and searches
 * for a cell without it (limited service) instead of waiting for an answer that never comes. */
static int sim_dead(uint8_t *resp, size_t max) {
	if (max < 2)
		return -ENOSPC;
	resp[0] = 0x6F;
	resp[1] = 0x00;
	return 2;
}

/*
 * The SIM card: platform/sim's T=0 exchange on the SIM line, the card started at the first
 * command (the ATR takes about 30 ms, 0.3 s when no card answers: platform/sim tries three
 * times). An exchange that fails on the line has been retried by platform/sim after a reset of
 * the card already; a card that still doesn't answer is reported dead (sim_dead()) and stays off
 * until something starts it again (services/telephony retries).
 */
int gsm_l1_sim(const uint8_t *apdu, size_t len, uint8_t *resp, size_t max) {
	static uint32_t refused[256 / 32];
	struct sim_atr atr;
	int ret;

	if (GSM_L1_RECEIVE_ONLY && len >= 2 && !sim_reads(apdu[1])) {
		if (max < 2)
			return -ENOSPC;
		if (!(refused[apdu[1] / 32] & 1u << apdu[1] % 32)) {
			refused[apdu[1] / 32] |= 1u << apdu[1] % 32;
			siegsm_log(SIEGSM_LOG_WARN, "sim: refused INS 0x%02X (read-only, receive only)", apdu[1]);
		}
		resp[0] = 0x98;
		resp[1] = 0x04;
		return 2;
	}
	if (!sim_up() && sim_start(&atr) != 0)
		return sim_dead(resp, max);
	ret = sim_apdu(apdu, len, resp, max);
	if (ret == -ETIMEDOUT || ret == -EIO) {
		sim_stop();
		return sim_dead(resp, max);
	}
	return ret;
}
