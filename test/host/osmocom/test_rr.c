/* SPDX-License-Identifier: MIT */
/*
 * The dedicated mode's channel changes, driven through RR's message handlers. What RR hands to
 * layers 1 and 2 is recorded instead of sent.
 */
#include <assert.h>
#include <string.h>
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/gsm/lapdm.h>

struct osmocom_ms;
struct osmo_timer_list;

static int record_rslms(struct msgb *msg, struct lapdm_channel *lc);
static void record_timer(struct osmo_timer_list *timer, int seconds, int microseconds);

/* Declared before the renaming, so that only RR's calls are taken. */
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/bb/common/l1ctl.h>
#include <siegsm/gsm_l1.h>
#include <siegsm/l23/osmo_l1ctl_inproc.h>

static struct {
	unsigned int dm_est, dm_rel, crypto, rach, access_failed;
	uint16_t arfcn;
	uint8_t algo;
	uint8_t key[8];
	uint8_t key_len;
	int timer_s, timer_us;
	unsigned int messages;
	uint8_t prim, len, l3[64];
	unsigned int slots; /* of the last access burst */
	unsigned int order, est_at, crypto_at;
	unsigned int steps[5], hopping, freq;
	struct osmo_l1ctl_handover step;
	uint16_t ma[64], freq_ma[64], freq_fn;
	uint8_t ma_len, freq_ma_len, ta;
	int t3124_ms;
} seen;

static int record_hopping(const uint16_t *ma, uint8_t len) {
	seen.dm_est++;
	seen.hopping++;
	seen.ma_len = len;
	memcpy(seen.ma, ma, len * sizeof(*ma));
	return 0;
}

static int record_freq(uint16_t fn) {
	seen.freq++;
	seen.freq_fn = fn;
	return 0;
}

static int record_freq_hopping(const uint16_t *ma, uint8_t len) {
	seen.freq++;
	seen.freq_ma_len = len;
	memcpy(seen.freq_ma, ma, len * sizeof(*ma));
	return 0;
}

static int record_dm_est(uint16_t arfcn) {
	seen.dm_est++;
	seen.arfcn = arfcn;
	seen.est_at = ++seen.order;
	return 0;
}

static int record_crypto(uint8_t algo, const uint8_t *key, uint8_t len) {
	seen.crypto++;
	seen.algo = algo;
	seen.key_len = len;
	if (key)
		memcpy(seen.key, key, len);
	seen.crypto_at = ++seen.order;
	return 0;
}

#define lapdm_rslms_recvmsg record_rslms
#define osmo_timer_schedule record_timer
#define l1ctl_tx_dm_est_req_h0(ms, arfcn, ...) record_dm_est(arfcn)
#define l1ctl_tx_dm_est_req_h1(ms, maio, hsn, ma, len, ...) record_hopping(ma, len)
#define l1ctl_tx_dm_freq_req_h0(ms, arfcn, tsc, fn) record_freq(fn)
#define l1ctl_tx_dm_freq_req_h1(ms, maio, hsn, ma, len, ...) record_freq_hopping(ma, len)
#define l1ctl_tx_crypto_req(ms, chan, algo, key, len) record_crypto(algo, key, len)
#define l1ctl_tx_dm_rel_req(ms) ((void)seen.dm_rel++, 0)
#define l1ctl_tx_reset_req(ms, type) 0
#define l1ctl_tx_param_req(ms, advance, power) (seen.ta = (advance), 0)
#define l1ctl_tx_data_req(ms, msg, chan, link) (msgb_free(msg), 0)
#define gsm322_access_failed record_access_failed
#define gsm322_link_lost record_link_lost
#define gsm322_c_event record_cell_event
#include "gsm48_rr.c"
#undef gsm322_access_failed
#undef gsm322_link_lost
#undef gsm322_c_event
#undef osmo_timer_schedule

struct l23_global_config l23_cfg;
extern void *tall_msgb_ctx;
struct llist_head ms_list;
void *l23_ctx;
char *config_dir;
int (*l23_app_start)(void), (*l23_app_work)(void), (*l23_app_exit)(void);
int quit;

int gsm_l1_tch_quality(void) {
	return -1;
}

int gsm_l1_tch_rxlev(void) {
	return -1;
}

static struct {
	unsigned int events, lost;
	bool same_cell, lost_first;
} idle; /* what the cell selection hears at the end of a connection */

void record_link_lost(struct osmocom_ms *ms) {
	(void)ms;
	idle.lost++;
}

int record_cell_event(struct osmocom_ms *ms, struct msgb *msg) {
	const struct gsm322_msg *gm = (void *)msg->data;

	(void)ms;
	if (gm->msg_type == GSM322_EVENT_RET_IDLE) {
		idle.events++;
		idle.same_cell = gm->same_cell;
		idle.lost_first = idle.lost;
	}
	return 0;
}

/* The packet side. */
static bool packet_registered;
static struct {
	unsigned int accesses, overs;
	bool resumed;
} packet;

void osmo_l23_gprs_circuit_access(struct osmocom_ms *m) {
	packet.accesses++;
}

bool osmo_l23_gprs_suspend(struct osmocom_ms *m, uint8_t request[11]) {
	for (unsigned int i = 0; i < 11; i++)
		request[i] = 0xa0 + i;
	return packet_registered;
}

void osmo_l23_gprs_circuit_over(struct osmocom_ms *m, bool resumed) {
	packet.overs++;
	packet.resumed = resumed;
}

void record_access_failed(void) {
	seen.access_failed++;
}

static struct osmocom_ms ms;
static int handover_result;

int osmo_l1ctl_handover(const struct osmo_l1ctl_handover *req) {
	seen.steps[req->step]++;
	seen.step = *req;
	return handover_result;
}

static struct gsm48_sysinfo si;

static int record_rslms(struct msgb *msg, struct lapdm_channel *lc) {
	struct abis_rsl_rll_hdr *rllh = msgb_l2(msg);

	(void)lc;
	assert(rllh);
	seen.prim = rllh->c.msg_type;
	seen.messages++;
	if (seen.prim == RSL_MT_CHAN_RQD) {
		const struct abis_rsl_cchan_hdr *cch = msgb_l2(msg);

		seen.slots = (cch->data[2] & 0x7f) << 8 | cch->data[3];
	}
	seen.len = 0;
	if (msgb_l3(msg) && msgb_l3len(msg) <= sizeof(seen.l3)) {
		seen.len = msgb_l3len(msg);
		memcpy(seen.l3, msgb_l3(msg), seen.len);
	}
	msgb_free(msg);
	return 0;
}

static void record_timer(struct osmo_timer_list *timer, int seconds, int microseconds) {
	if (timer == &ms.rrlayer.t3124)
		seen.t3124_ms = seconds * 1000 + microseconds / 1000;
	if (timer == &ms.rrlayer.t3122) /* it has to run */
		osmo_timer_schedule(timer, seconds, microseconds);
	if (timer != &ms.rrlayer.t_starting && timer != &ms.rrlayer.t3126)
		return;
	seen.timer_s = seconds;
	seen.timer_us = microseconds;
}

/* A connection on the SDCCH/8 of timeslot 1, carrier 30. */
static void dedicated(void) {
	struct gsm48_rrlayer *rr = &ms.rrlayer;

	memset(&ms, 0, sizeof(ms));
	memset(&si, 0, sizeof(si));
	memset(&seen, 0, sizeof(seen));
	cipher_started = false;
	rr->ms = &ms;
	INIT_LLIST_HEAD(&rr->rsl_upqueue);
	INIT_LLIST_HEAD(&rr->downqueue);
	INIT_LLIST_HEAD(&ms.mmlayer.rr_upqueue);
	rr->state = GSM48_RR_ST_DEDICATED;
	rr->cd_now.chan_nr = 0x41;
	rr->cd_now.arfcn = 30;
	ms.cellsel.si = &si;
	ms.cellsel.arfcn = ms.cellsel.arfci = 30;
	ms.cellsel.list[30].sysinfo = &si;
	ho.step = HO_NONE;
	ho_moved = false;
	handover_result = 0;
	rr->cd_now.ind_ta = 5;
	rr->cd_now.ind_tx_power = 7;
	memset(ms.settings.freq_map, 0xff, sizeof(ms.settings.freq_map));
	ms.settings.full_v1 = 1;
	ms.settings.a5_1 = 1;
	ms.support.a5_1 = 1;
	memset(ms.subscr.key, 0x5a, sizeof(ms.subscr.key));
	ms.subscr.key_seq = 2;
	ms.meas.last_fn = 1000;
}

static void receive(int (*handler)(struct osmocom_ms *, struct msgb *), const uint8_t *data, size_t len) {
	struct msgb *msg = msgb_alloc_headroom(256, 64, "test");

	memcpy(msgb_put(msg, len), data, len);
	msg->l3h = msg->data;
	handler(&ms, msg);
	msgb_free(msg);
}

/* To the SDCCH/8's subchannel 1 on carrier 62; `more` follows. */
static void assignment(const uint8_t *more, size_t len) {
	uint8_t data[32] = {0x06, GSM48_MT_RR_ASS_CMD, 0x49, 0x00, 62, 0x05};

	memcpy(data + 6, more, len);
	receive(gsm48_rr_rx_ass_cmd, data, 6 + len);
}

static void confirm(int (*handler)(struct osmocom_ms *, struct msgb *)) {
	handler(&ms, NULL);
}

static void failure(uint8_t prim, uint8_t type, uint8_t cause) {
	assert(seen.prim == prim);
	assert(seen.len == 3 && seen.l3[0] == GSM48_PDISC_RR);
	assert(seen.l3[1] == type && seen.l3[2] == cause);
}

static void test_assignment_fails(void) {
	dedicated();
	assignment(NULL, 0);
	assert(seen.prim == RSL_MT_SUSP_REQ);
	confirm(gsm48_rr_susp_cnf_dedicated);
	assert(seen.dm_est == 1 && seen.arfcn == 62);
	assert(seen.prim == RSL_MT_RES_REQ && seen.l3[1] == GSM48_MT_RR_ASS_COMPL);
	/* No answer on the new channel: layer 2 gives up. Every message sent has been freed. */
	size_t messages = talloc_total_blocks(tall_msgb_ctx);

	confirm(gsm48_rr_rel_cnf);
	assert(talloc_total_blocks(tall_msgb_ctx) == messages);
	assert(seen.dm_est == 2 && seen.arfcn == 30);
	failure(RSL_MT_RECON_REQ, 0x2f, 0x6f);
	assert(ms.rrlayer.cd_now.chan_nr == 0x41);
}

/* How long layer 2 waits before it repeats a frame, and how often, follow the channel. */
static void test_repetition(void) {
	static const uint8_t speech[] = {0x06, GSM48_MT_RR_ASS_CMD, 0x0a, 0x00, 62, 0x05, GSM48_IE_CHANMODE_1, 0x01};
	const struct lapd_datalink *dl = &ms.lapdm_channel.lapdm_dcch.datalink[DL_SAPI0].dl;

	dedicated();
	receive(gsm48_rr_rx_ass_cmd, speech, sizeof(speech));
	confirm(gsm48_rr_susp_cnf_dedicated);
	assert(seen.prim == RSL_MT_RES_REQ && ms.rrlayer.cd_now.chan_nr == 0x0a);
	/* 8 blocks of 20 ms, and the way to the air and back */
	assert(dl->t200_sec == 0 && dl->t200_usec == 220000 && dl->n200 == 34);
	confirm(gsm48_rr_rel_cnf);
	assert(ms.rrlayer.cd_now.chan_nr == 0x41);
	assert(dl->t200_sec == 1 && dl->t200_usec == 0 && dl->n200 == 23);
	gsm48_rr_set_link_timers(&ms, 0x12);
	assert(dl->t200_sec == 0 && dl->t200_usec == 260000 && dl->n200 == 29);
}

static void test_assignment_refused(void) {
	/* A TCH/F with a mode the phone doesn't have. */
	static const uint8_t data[] = {0x06, GSM48_MT_RR_ASS_CMD, 0x0a, 0x00, 62, 0x05, GSM48_IE_CHANMODE_1, 0x77};

	dedicated();
	receive(gsm48_rr_rx_ass_cmd, data, sizeof(data));
	failure(RSL_MT_DATA_REQ, 0x2f, GSM48_RR_CAUSE_CHAN_MODE_UNACCT);
	assert(!seen.dm_rel && ms.rrlayer.modify_state == GSM48_RR_MOD_NONE);
}

/* To cell 62 with the colour codes 2 and 5: `chan` on carrier 63 with TSC 3, power 5; `more` follows. */
static void command(uint8_t chan, const uint8_t *more, size_t len) {
	uint8_t data[64] = {0x06, GSM48_MT_RR_HANDO_CMD, 0, 62, chan, 3 << 5, 63, 0x77, 0x05};

	((struct gsm48_ho_cmd *)(data + 2))->cell_desc = (struct gsm48_cell_desc){.ncc = 2, .bcc = 5, .arfcn_lo = 62};
	memcpy(data + 9, more, len);
	receive(gsm48_rr_rx_hando_cmd, data, 9 + len);
}

static void event(uint8_t type, uint32_t fn, uint32_t frames, uint16_t ticks) {
	const struct osmo_l1ctl_handover_ind ind = {.event = type, .fn = fn, .frames = frames, .ticks = ticks};

	gsm48_rr_handover_ind(&ms, &ind);
}

/* The command up to the point where layer 1 looks for the cell. */
static void leave(uint8_t chan, const uint8_t *more, size_t len) {
	command(chan, more, len);
	assert(seen.prim == RSL_MT_SUSP_REQ && ms.rrlayer.modify_state == GSM48_RR_MOD_HANDO);
	confirm(gsm48_rr_susp_cnf_dedicated);
	confirm(gsm48_rr_susp_cnf_dedicated); /* a second command's: nothing new */
	assert(seen.steps[GSM_L1_HANDOVER_SYNC] == 1 && seen.step.arfcn == 62 && seen.step.bsic == 0x15);
	assert(!seen.dm_rel && !seen.dm_est && !ms.rrlayer.dm_est && seen.t3124_ms >= 4000);
	assert(ms.cellsel.si == &si);
}

static void complete(uint8_t ta) {
	assert(seen.prim == RSL_MT_RES_REQ && seen.l3[1] == GSM48_MT_RR_HANDO_COMPL && seen.l3[2] == 0);
	assert(ms.rrlayer.cd_now.ind_ta == ta && ms.rrlayer.cd_now.arfcn == 63);
	assert(!seen.steps[GSM_L1_HANDOVER_KEEP]);
	confirm(gsm48_rr_estab_cnf_dedicated);
	assert(seen.steps[GSM_L1_HANDOVER_KEEP] == 1 && ms.rrlayer.modify_state == GSM48_RR_MOD_NONE);
	assert(ms.cellsel.arfcn == 62 && ms.cellsel.arfci == 62 && ms.cellsel.si == ms.cellsel.list[62].sysinfo);
	assert(ms.cellsel.si->bsic == 0x15 && !seen.steps[GSM_L1_HANDOVER_RETURN]);
}

/* Everything of the old channel is back, and the failure goes out on it. */
static void returned(uint8_t cause) {
	assert(seen.steps[GSM_L1_HANDOVER_RETURN] == 1 && !seen.steps[GSM_L1_HANDOVER_KEEP] && !seen.dm_rel);
	assert(seen.arfcn == 30 && seen.ta == 5 && ms.rrlayer.dm_est);
	failure(RSL_MT_RECON_REQ, 0x28, cause);
	assert(ms.rrlayer.state == GSM48_RR_ST_DEDICATED && ms.rrlayer.cd_now.chan_nr == 0x41);
	assert(ms.rrlayer.cd_now.arfcn == 30 && ms.rrlayer.cd_now.ind_tx_power == 7);
	assert(ms.cellsel.arfcn == 30 && ms.cellsel.arfci == 30 && ms.cellsel.si == &si);
	unsigned int messages = seen.messages;

	/* What comes late changes nothing. */
	event(GSM_L1_HANDOVER_FOUND, 1, 0, 0);
	event(GSM_L1_HANDOVER_STARTED, 1, 0, 0);
	timeout_rr_t3124(&ms.rrlayer);
	receive(gsm48_rr_rx_acch, (const uint8_t[]){0x06, GSM48_MT_RR_HANDO_INFO, 9}, 3);
	assert(seen.messages == messages && seen.steps[GSM_L1_HANDOVER_RETURN] == 1);
	confirm(gsm48_rr_estab_cnf_dedicated);
	assert(ms.rrlayer.modify_state == GSM48_RR_MOD_NONE && ms.cellsel.si == &si && !ho_moved);
}

static void test_handover_not_synchronised(void) {
	for (int tch = 0; tch < 2; tch++) {
		dedicated();
		leave(tch ? 0x0a : 0x49, NULL, 0);
		event(GSM_L1_HANDOVER_FOUND, 5000, 10, 100);
		assert(seen.steps[GSM_L1_HANDOVER_ACCESS] == 1 && seen.step.until_advance && seen.step.reference == 0x77);
		assert(seen.dm_est == 1 && seen.arfcn == 63 && ms.rrlayer.cd_now.ind_tx_power == 5);
		assert(seen.prim != RSL_MT_RES_REQ); /* layer 2 waits for the answer */
		/* The time runs from the first burst. */
		assert(seen.t3124_ms >= 1300);
		event(GSM_L1_HANDOVER_STARTED, 5003, 0, 0);
		assert(seen.t3124_ms == (tch ? 320 : 675));
		receive(gsm48_rr_rx_acch, (const uint8_t[]){0x06, GSM48_MT_RR_HANDO_INFO, 9}, 3);
		assert(seen.steps[GSM_L1_HANDOVER_ADVANCE] == 1 && seen.step.timing_advance == 9);
		receive(gsm48_rr_rx_acch, (const uint8_t[]){0x06, GSM48_MT_RR_HANDO_INFO, 9}, 3); /* repeated */
		assert(seen.steps[GSM_L1_HANDOVER_ADVANCE] == 1);
		complete(9);
	}
}

static uint8_t synchronised(uint16_t ticks) {
	static const uint8_t sync[] = {GSM48_IE_SYNC_IND_HO << 4 | 1};

	dedicated();
	leave(0x0a, sync, sizeof(sync));
	event(GSM_L1_HANDOVER_FOUND, 5000, 0, ticks);
	return seen.steps[GSM_L1_HANDOVER_RETURN] ? 0xff : ms.rrlayer.cd_now.ind_ta;
}

static void test_handover_synchronised(void) {
	/* Four ticks of difference are a step of the advance; the old channel has 5. */
	assert(synchronised(40) == 15);
	assert(seen.steps[GSM_L1_HANDOVER_ACCESS] == 1 && !seen.step.until_advance && seen.ta == 15);
	complete(15);
	assert(synchronised(10000 - 14) == 2);
	assert(synchronised(10000 - 40) == 0 && synchronised(58 * 4) == 63);
	assert(synchronised(59 * 4) == 0xff);
	returned(8);
	assert(synchronised(5000) == 0xff);

	/* Out of range is no matter with the NCI bit; access bursts are optional with the power command's. */
	static const uint8_t nci[] = {GSM48_IE_SYNC_IND_HO << 4 | 9};

	dedicated();
	leave(0x0a, nci, sizeof(nci));
	event(GSM_L1_HANDOVER_FOUND, 5000, 0, 400);
	complete(63);

	/* The time difference: a frame number ten lower in the new cell, and 40 ticks. */
	static const uint8_t rot[] = {GSM48_IE_SYNC_IND_HO << 4 | 5};

	dedicated();
	leave(0x0a, rot, sizeof(rot));
	event(GSM_L1_HANDOVER_FOUND, 5000, GSM_L1_HYPERFRAME - 10, 40);
	uint32_t difference = (10 * 2500 + 10 + 5) << 3;

	assert(seen.len == 8 && seen.l3[3] == GSM48_IE_MOB_OVSERV_DIF && seen.l3[4] == 3);
	assert(seen.l3[5] == difference >> 16 && seen.l3[6] == (uint8_t)(difference >> 8) && seen.l3[7] == (uint8_t)difference);
	complete(15);

	/* The command gives the advance, or 1 is meant. */
	for (int given = 0; given < 2; given++) {
		static const uint8_t pre[] = {GSM48_IE_SYNC_IND_HO << 4 | 2, GSM48_IE_TIMING_ADVANCE, 21};

		dedicated();
		leave(0x0a, pre, given ? 3 : 1);
		event(GSM_L1_HANDOVER_FOUND, 5000, 0, 3000);
		complete(given ? 21 : 1);
	}
}

static void test_handover_optional_access(void) {
	uint8_t data[] = {0x06, GSM48_MT_RR_HANDO_CMD, 0, 62, 0x0a, 3 << 5, 63, 0x77, 0x85, GSM48_IE_SYNC_IND_HO << 4 | 1};
	uint8_t tx_power, optional;

	gsm48_decode_power_cmd_acc((struct gsm48_power_cmd *)&data[8], &tx_power, &optional);
	assert(optional && tx_power == 5);
	dedicated();
	receive(gsm48_rr_rx_hando_cmd, data, sizeof(data));
	confirm(gsm48_rr_susp_cnf_dedicated);
	event(GSM_L1_HANDOVER_FOUND, 5000, 0, 0);
	assert(!seen.steps[GSM_L1_HANDOVER_ACCESS] && seen.dm_est == 1 && seen.prim == RSL_MT_RES_REQ);
}

static void test_handover_refused(void) {
	/* Pseudo-synchronised, a mode the phone lacks, an algorithm never started: the channel stays. */
	static const struct {
		uint8_t more[2], len, cause;
	} bad[] = {{{GSM48_IE_SYNC_IND_HO << 4 | 3}, 1, 0x5f}, {{GSM48_IE_CHANMODE_1, 0x77}, 2, 9}, {{0x91}, 1, 0x6f}};

	for (unsigned int i = 0; i <= ARRAY_SIZE(bad); i++) {
		dedicated();
		if (i == ARRAY_SIZE(bad)) /* a carrier outside the phone's bands */
			ms.settings.freq_map[62 >> 3] &= ~(1 << (62 & 7));
		command(0x0a, i < ARRAY_SIZE(bad) ? bad[i].more : NULL, i < ARRAY_SIZE(bad) ? bad[i].len : 0);
		failure(RSL_MT_DATA_REQ, 0x28, i < ARRAY_SIZE(bad) ? bad[i].cause : 0x0a);
		assert(seen.messages == 1 && !seen.dm_rel && !seen.dm_est && !seen.steps[GSM_L1_HANDOVER_SYNC]);
		assert(ms.rrlayer.modify_state == GSM48_RR_MOD_NONE && ms.rrlayer.cd_now.arfcn == 30);
	}
}

static void test_handover_fails(void) {
	/* No such cell, or not a word from layer 1. */
	for (int silent = 0; silent < 2; silent++) {
		dedicated();
		leave(0x0a, NULL, 0);
		if (silent)
			timeout_rr_t3124(&ms.rrlayer);
		else
			event(GSM_L1_HANDOVER_FAILED, 0, 0, 0);
		returned(0);
	}
	/* No answer to the access, before or after its first burst. */
	for (int started = 0; started < 2; started++) {
		dedicated();
		leave(0x0a, NULL, 0);
		event(GSM_L1_HANDOVER_FOUND, 5000, 0, 0);
		if (started)
			event(GSM_L1_HANDOVER_STARTED, 5000, 0, 0);
		timeout_rr_t3124(&ms.rrlayer);
		returned(3);
	}
	/* The link isn't resumed on the new channel. */
	for (int prim = 0; prim < 2; prim++) {
		assert(synchronised(0) == 5);
		confirm(prim ? gsm48_rr_rel_cnf : gsm48_rr_rel_ind);
		returned(8);
	}
	/* Layer 1 refuses. */
	dedicated();
	command(0x0a, NULL, 0);
	handover_result = -EPERM;
	confirm(gsm48_rr_susp_cnf_dedicated);
	returned(8);
	/* The old channel is gone as well: the connection ends. */
	dedicated();
	leave(0x0a, NULL, 0);
	event(GSM_L1_HANDOVER_FAILED, 0, 0, 0);
	confirm(gsm48_rr_rel_ind);
	assert(ms.rrlayer.state == GSM48_RR_ST_IDLE && !ms.rrlayer.modify_state);
	assert(!llist_empty(&ms.mmlayer.rr_upqueue));
}

/* A hang-up and a lost signal at every point end the connection, on the old cell. */
static void test_handover_released(void) {
	for (int at = 0; at < 6; at++) {
		dedicated();
		leave(0x49, NULL, 0);
		if (at / 2 > 0)
			event(GSM_L1_HANDOVER_FOUND, 5000, 0, 0);
		if (at / 2 > 1)
			receive(gsm48_rr_rx_acch, (const uint8_t[]){0x06, GSM48_MT_RR_HANDO_INFO, 9}, 3);
		if (at % 2)
			gsm48_rr_los(&ms);
		else
			confirm(gsm48_rr_abort_req);
		assert(seen.prim == RSL_MT_REL_REQ && ms.rrlayer.state == GSM48_RR_ST_REL_PEND);
		assert(ho.step == HO_NONE && !ms.rrlayer.modify_state && ms.cellsel.si == &si && ms.cellsel.arfcn == 30);
		confirm(gsm48_rr_rel_cnf);
		assert(ms.rrlayer.state == GSM48_RR_ST_IDLE && seen.dm_rel == 1);
	}
}

/* The old cell's hopping channel comes back with its own frequencies. */
static void test_handover_hopping(void) {
	/* The new cell's allocation, 70 and 72 in bitmap 0, and both of it. */
	uint8_t more[] = {GSM48_IE_CELL_CH_DESC, [2 + 5] = 0, [2 + 15] = 0, 0, 0, 0};
	size_t len = 17;

	memset(more + 1, 0, 16);
	more[1 + 15 - 69 / 8] |= 1 << (69 % 8);
	more[1 + 15 - 71 / 8] |= 1 << (71 % 8);
	more[len++] = GSM48_IE_MA_AFTER;
	more[len++] = 1;
	more[len++] = 0x03;

	dedicated();
	for (unsigned int i = 40; i < 43; i++)
		si.freq[i].mask |= FREQ_TYPE_SERV;
	si.si1 = 1;
	ms.rrlayer.cd_now.h = 1;
	ms.rrlayer.cd_now.mob_alloc_lv[0] = 1;
	ms.rrlayer.cd_now.mob_alloc_lv[1] = 0x05;
	uint8_t data[64] = {0x06, GSM48_MT_RR_HANDO_CMD, 0, 62, 0x0a, 3 << 5 | 0x10, 0, 0x77, 0x05};

	memcpy(data + 9, more, len);
	receive(gsm48_rr_rx_hando_cmd, data, 9 + len);
	confirm(gsm48_rr_susp_cnf_dedicated);
	event(GSM_L1_HANDOVER_FOUND, 5000, 0, 0);
	assert(seen.hopping == 1 && seen.ma_len == 2 && seen.ma[0] == 70 && seen.ma[1] == 72);
	timeout_rr_t3124(&ms.rrlayer);
	assert(seen.hopping == 2 && seen.ma_len == 2 && seen.ma[0] == 40 && seen.ma[1] == 42);
	failure(RSL_MT_RECON_REQ, 0x28, 3);
}

/* It is the new cell's, so it counts from there: 150 frames after the cell was found. */
static void test_handover_starting_time(void) {
	unsigned int fn = 5150, t1 = fn / 1326 % 32, t3 = fn % 51, t2 = fn % 26;
	uint8_t more[] = {GSM48_IE_START_TIME, t1 << 3 | t3 >> 3, (t3 & 7) << 5 | t2,
	                  GSM48_IE_CH_DESC_1_BEFORE, 0x0a, 3 << 5, 64};

	dedicated();
	leave(0x0a, more, 3);
	assert(!seen.timer_us);
	event(GSM_L1_HANDOVER_FOUND, 5000, 0, 0);
	assert(!seen.dm_est && seen.timer_s == 0 && seen.timer_us >= 685000 && seen.timer_us <= 700000);
	timeout_rr_t_starting(&ms.rrlayer);
	assert(seen.dm_est == 1 && seen.arfcn == 63 && seen.steps[GSM_L1_HANDOVER_ACCESS] == 1);

	/* A channel for the time before it. */
	dedicated();
	leave(0x0a, more, sizeof(more));
	event(GSM_L1_HANDOVER_FOUND, 5000, 0, 0);
	assert(seen.dm_est == 1 && seen.arfcn == 64 && seen.freq == 1 && seen.freq_fn == fn);

	/* Gone by. */
	dedicated();
	leave(0x0a, more, sizeof(more));
	event(GSM_L1_HANDOVER_FOUND, 5151, 0, 0);
	assert(seen.dm_est == 1 && seen.arfcn == 63 && !seen.freq);
}

/* With and without a cipher, both ways. */
static void test_handover_cipher(void) {
	static const uint8_t off[] = {0x90};

	dedicated();
	receive(gsm48_rr_rx_cip_mode_cmd, (const uint8_t[]){0x06, GSM48_MT_RR_CIPH_M_CMD, 0x01}, 3);
	leave(0x0a, off, sizeof(off));
	seen.crypto = 0;
	event(GSM_L1_HANDOVER_FOUND, 5000, 0, 0);
	assert(seen.crypto == 1 && !seen.algo && !ms.rrlayer.cipher_on);
	timeout_rr_t3124(&ms.rrlayer);
	assert(seen.crypto == 2 && seen.algo == 1 && ms.rrlayer.cipher_on && seen.crypto_at > seen.est_at);
}

/* After a location update the phone goes back to its cell, but not to one it was handed over from. */
static void test_handover_then_idle(void) {
	assert(synchronised(0) == 5);
	complete(5);
	assert(ho_moved);
	new_rr_state(&ms.rrlayer, GSM48_RR_ST_IDLE);
	assert(!ho_moved && ms.cellsel.arfcn == 62);
	assert(ms.cellsel.si->freq[62].mask & FREQ_TYPE_NCELL);
}

static void test_starting_time(void) {
	/* 150 frames after the last block: 692 ms. T1' = fn / 1326 mod 32, T3, T2. */
	unsigned int fn = 1150, t1 = fn / 1326 % 32, t3 = fn % 51, t2 = fn % 26;
	uint8_t start[] = {GSM48_IE_START_TIME, t1 << 3 | t3 >> 3, (t3 & 7) << 5 | t2};

	dedicated();
	assignment(start, sizeof(start));
	assert(ms.rrlayer.modify_state == GSM48_RR_MOD_ASSIGN && !seen.messages);
	assert(seen.timer_s == 0);
	assert(seen.timer_us >= 680000 && seen.timer_us <= 700000);
}

/* The elements that give a hopping channel's carriers, 70 and 72, after and before the starting time. */
static const struct {
	uint8_t len, after[11], before[11];
} lists[] = {
	{3, {GSM48_IE_MA_AFTER, 1, 3}, {GSM48_IE_MA_BEFORE, 1, 3}},
	{6, {GSM48_IE_FREQ_L_AFTER, 4, 0x8e, 35, 0x20}, {GSM48_IE_FREQ_L_BEFORE, 4, 0x8e, 35, 0x20}},
	{10, {GSM48_IE_FRQSHORT_AFTER, 0x8e, 35, 0x20}, {GSM48_IE_FRQSHORT_BEFORE, 0x8e, 35, 0x20}},
	{10, {GSM48_IE_F_CH_SEQ_AFTER, 70, 0x20}, {GSM48_IE_F_CH_SEQ_BEFORE, 70, 0x20}},
};

static bool two_carriers(const uint16_t *ma, uint8_t len) {
	return len == 2 && ma[0] == 70 && ma[1] == 72;
}

/* An assignment to a hopping channel names its carriers in any of the four ways. */
static void test_assignment_hopping(void) {
	static const uint8_t time[] = {GSM48_IE_START_TIME, 1150 / 1326 % 32 << 3 | 1150 % 51 >> 3,
	                               (1150 % 51 & 7) << 5 | 1150 % 26,
	                               GSM48_IE_CH_DESC_1_BEFORE, 0x0b, 3 << 5 | 0x10, 0};

	for (unsigned int i = 0; i < 3 * ARRAY_SIZE(lists); i++) {
		unsigned int list = i % ARRAY_SIZE(lists), way = i / ARRAY_SIZE(lists);
		bool hopping = way != 1; /* 1: before the time only */
		uint8_t data[64] = {0x06, GSM48_MT_RR_ASS_CMD, 0x0a, hopping ? 3 << 5 | 0x10 : 3 << 5, hopping ? 0 : 62, 0x05};
		size_t len = 6;

		if (way) {
			memcpy(data + len, time, sizeof(time));
			len += sizeof(time);
		}
		memcpy(data + len, hopping ? lists[list].after : lists[list].before, lists[list].len);
		len += lists[list].len;
		dedicated();
		si.freq[70].mask = si.freq[72].mask = FREQ_TYPE_SERV;
		receive(gsm48_rr_rx_ass_cmd, data, len);
		assert(seen.prim == RSL_MT_SUSP_REQ);
		confirm(gsm48_rr_susp_cnf_dedicated);
		assert(seen.hopping == 1 && two_carriers(seen.ma, seen.ma_len) && seen.freq == (way > 0));
		assert(way < 2 || two_carriers(seen.freq_ma, seen.freq_ma_len));
	}
}

/* TS 45.002 6.2.3: the hopping list begins with the lowest ARFCN, 0 too. In a mobile allocation's bits it
 * comes after the cell's other channels (TS 44.018 10.5.2.21). */
static void test_assignment_hopping_arfcn_0(void) {
	static const struct {
		uint8_t len, element[11];
		uint16_t ma[3];
		uint8_t n;
	} with_0[] = {
		{3, {GSM48_IE_MA_AFTER, 1, 0x05}, {0, 70}, 2},
		{3, {GSM48_IE_MA_AFTER, 1, 0x07}, {0, 70, 72}, 3},
		{3, {GSM48_IE_MA_AFTER, 1, 0x04}, {0}, 1},
		{3, {GSM48_IE_MA_AFTER, 1, 0x03}, {70, 72}, 2},
		{6, {GSM48_IE_FREQ_L_AFTER, 4, 0x8e, 0, 0x20}, {0, 2}, 2},
		{10, {GSM48_IE_FRQSHORT_AFTER, 0x8e, 0, 0x20}, {0, 2}, 2},
		{10, {GSM48_IE_F_CH_SEQ_AFTER, 0, 0x20}, {0, 2}, 2},
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(with_0); i++) {
		uint8_t data[64] = {0x06, GSM48_MT_RR_ASS_CMD, 0x0a, 3 << 5 | 0x10, 0, 0x05};

		memcpy(data + 6, with_0[i].element, with_0[i].len);
		dedicated();
		si.freq[0].mask = si.freq[70].mask = si.freq[72].mask = FREQ_TYPE_SERV;
		receive(gsm48_rr_rx_ass_cmd, data, 6 + with_0[i].len);
		assert(seen.prim == RSL_MT_SUSP_REQ);
		confirm(gsm48_rr_susp_cnf_dedicated);
		assert(seen.hopping == 1 && seen.ma_len == with_0[i].n);
		assert(!memcmp(seen.ma, with_0[i].ma, seen.ma_len * sizeof(seen.ma[0])));
	}
}

static void cipher_command(uint8_t setting) {
	const uint8_t data[] = {0x06, GSM48_MT_RR_CIPH_M_CMD, setting};

	receive(gsm48_rr_rx_cip_mode_cmd, data, sizeof(data));
}

static void change_with(uint8_t cipher_mode_setting) {
	assignment(&cipher_mode_setting, 1);
	assert(seen.prim == RSL_MT_SUSP_REQ);
	seen.crypto = seen.dm_est = 0;
	confirm(gsm48_rr_susp_cnf_dedicated);
	assert(seen.dm_est == 1);
}

static void test_cipher(void) {
	uint8_t kc[8];

	memset(kc, 0x5a, sizeof(kc));

	/* The command keeps the setting unless it has its own. */
	dedicated();
	cipher_command(0x01);
	assert(seen.crypto == 1 && seen.algo == 1);
	assignment(NULL, 0);
	confirm(gsm48_rr_susp_cnf_dedicated);
	assert(seen.crypto == 2 && seen.algo == 1);

	/* Off with the change, and on again when the new channel fails. */
	dedicated();
	cipher_command(0x01);
	change_with(0x90);
	assert(seen.crypto == 1 && seen.algo == 0 && !ms.rrlayer.cipher_on);
	assert(seen.key_len == 8 && !memcmp(seen.key, kc, 8));
	assert(seen.crypto_at < seen.est_at);
	seen.crypto = 0;
	confirm(gsm48_rr_rel_cnf);
	assert(seen.crypto == 1 && seen.algo == 1 && ms.rrlayer.cipher_on);

	/* On with the change, after "no ciphering" was commanded. */
	dedicated();
	cipher_command(0x00);
	change_with(0x91);
	assert(seen.crypto == 1 && seen.algo == 1 && ms.rrlayer.cipher_on);
	confirm(gsm48_rr_rel_cnf);
	assert(seen.algo == 0 && !ms.rrlayer.cipher_on);

	/* Never commanded, no key, no such algorithm: refused, the channel stays. */
	dedicated();
	assignment((const uint8_t[]){0x91}, 1);
	failure(RSL_MT_DATA_REQ, 0x2f, 0x6f);
	dedicated();
	cipher_command(0x00);
	ms.subscr.key_seq = 7;
	assignment((const uint8_t[]){0x91}, 1);
	failure(RSL_MT_DATA_REQ, 0x2f, 0x6f);
	dedicated();
	cipher_command(0x00);
	assignment((const uint8_t[]){0x95}, 1);
	failure(RSL_MT_DATA_REQ, 0x2f, 0x5f);
	assert(!seen.dm_rel);
}

/* What the phone offers. */
static void test_support(void) {
	dedicated();
	gsm_support_init(&ms);
	assert(!ms.support.half_v1 && !ms.support.half_v3 && ms.support.ch_cap == GSM_CAP_SDCCH_TCHF);
}

static void test_classmark(void) {
	static const uint8_t enquiry[] = {0x06, GSM48_MT_RR_CLSM_ENQ};
	const struct gsm48_classmark2 *cm2 = (const void *)(seen.l3 + 3);

	/* A phone with one band has a classmark 3 as well. */
	for (int bands = 0; bands < 2; bands++) {
		dedicated();
		gsm_support_init(&ms);
		ms.settings.p_gsm = 1;
		ms.settings.dcs = ms.settings.e_gsm = bands;
		receive(gsm48_rr_rx_cm_enq, enquiry, sizeof(enquiry));
		assert(seen.messages == 1 && seen.l3[1] == GSM48_MT_RR_CLSM_CHG && seen.l3[2] == 3);
		assert(cm2->cm3 && !cm2->vgcs && !cm2->vbs && !cm2->cmsp && cm2->rev_lev == 1);
		assert(seen.l3[6] == GSM48_IE_CLASSMARK3 && seen.l3[7] && seen.len == 8 + seen.l3[7]);

		struct gsm48_classmark2 alone = {0};
		gsm48_rr_enc_cm2(&ms, &alone, 30);
		assert(!memcmp(&alone, cm2, sizeof(alone)));
	}
}

/* A channel request on a cell with the given Tx-integer; `left` more bursts to send. */
static void request_channel(uint8_t tx_integer, bool combined, unsigned int left) {
	struct gsm48_rrlayer *rr = &ms.rrlayer;

	dedicated();
	rr->state = GSM48_RR_ST_CONN_PEND;
	rr->n_chan_req = left + 1;
	ms.cellsel.ccch_state = GSM322_CCCH_ST_DATA;
	ms.cellsel.selected = 1;
	ms.cellsel.sel_si.si3 = 1;
	ms.cellsel.sel_si.tx_integer = tx_integer;
	ms.cellsel.sel_si.ccch_conf = combined;
	assert(gsm48_rr_tx_rand_acc(&ms, NULL) == 0);
	assert(seen.prim == RSL_MT_CHAN_RQD);
}

/* The first burst goes out in one of max(T, 8) slots, the next one S slots later. */
static void test_burst_spread(void) {
	static const struct {
		uint8_t tx_integer, first;
	} cells[] = {{3, 8}, {7, 8}, {8, 8}, {20, 20}};

	for (unsigned int i = 0; i < ARRAY_SIZE(cells); i++) {
		unsigned int most = 0;

		for (unsigned int j = 0; j < 1000; j++) {
			request_channel(cells[i].tx_integer, false, 1);
			if (seen.slots > most)
				most = seen.slots;
			assert(gsm48_rr_tx_rand_acc(&ms, NULL) == 0);
			assert(seen.slots >= 55 && seen.slots < 217u + cells[i].tx_integer);
		}
		assert(most == cells[i].first - 1u);
	}
}

/* T3126: T + 2S slots of the RACH, a frame each, and about two on a combined CCCH. */
static void test_assignment_wait(void) {
	static const struct {
		uint8_t tx_integer;
		bool combined;
		unsigned int frames;
	} cells[] = {{10, false, 228}, {50, false, 160}, {32, false, 466}, {3, true, 194}, {25, true, 418}};

	for (unsigned int i = 0; i < ARRAY_SIZE(cells); i++) {
		request_channel(cells[i].tx_integer, cells[i].combined, 0);
		assert(gsm48_rr_tx_rand_acc(&ms, NULL) == 0);
		int us = seen.timer_s * 1000000 + seen.timer_us;

		assert(seen.timer_us < 1000000 && abs(us - (int)(cells[i].frames * 60000 / 13)) <= 1);
	}
}

/* Only silence is a reason to leave the cell. */
static void test_access_fails(void) {
	uint8_t reject[23] = {0x4d, 0x06, GSM48_MT_RR_IMM_ASS_REJ, 0x00, 0x11};

	for (unsigned int i = 0; i < 3; i++) {
		request_channel(10, false, 0);
		ms.rrlayer.cr_hist[0].valid = 1;
		ms.rrlayer.cr_hist[0].ref.ra = 0x11;
		if (i == 1) {
			receive(gsm48_rr_rx_imm_ass_rej, reject, sizeof(reject));
			assert(!ms.rrlayer.n_chan_req);
		}
		timeout_rr_t3126(&ms.rrlayer);
		assert(seen.access_failed == (i != 1));
		assert(ms.rrlayer.state == GSM48_RR_ST_IDLE);
	}
}

/* RR's answer to a request of MM's: the reject's cause, or 0 once the cell's checks are passed.
 * The request ends there, as it has no message. */
static uint8_t establish(uint8_t cause) {
	struct msgb *msg = gsm48_rr_msgb_alloc(GSM48_RR_EST_REQ);

	((struct gsm48_rr_hdr *)msg->data)->cause = cause;
	ms.rrlayer.state = GSM48_RR_ST_IDLE;
	int ret = gsm48_rr_est_req(&ms, msg);
	msgb_free(msg);
	msg = msgb_dequeue(&ms.mmlayer.rr_upqueue);
	if (!msg) {
		assert(ret == -EINVAL);
		return 0;
	}
	cause = ((struct gsm48_rr_hdr *)msg->data)->cause;
	msgb_free(msg);
	return cause;
}

/* The wait after a reject is for the cell that sent it. */
static void test_reject_wait(void) {
	uint8_t reject[23] = {0x4d, 0x06, GSM48_MT_RR_IMM_ASS_REJ, 0x00, 0x11, 0, 0, 20};
	struct osmo_cell_global_id *cell = &ms.cellsel.sel_cgi;

	for (unsigned int i = 0; i < 3; i++) {
		request_channel(10, false, 0);
		ms.cellsel.state = GSM322_C3_CAMPED_NORMALLY;
		ms.subscr.acc_class = 1;
		*cell = (struct osmo_cell_global_id){.lai = {.plmn = {.mcc = 1, .mnc = 1}, .lac = 1}, .cell_identity = 1};
		ms.rrlayer.cr_hist[0].valid = 1;
		ms.rrlayer.cr_hist[0].ref.ra = 0x11;
		receive(gsm48_rr_rx_imm_ass_rej, reject, sizeof(reject));
		assert(establish(RR_EST_CAUSE_OTHER_SDCCH) == RR_REL_CAUSE_T3122);
		if (i == 0)
			cell->cell_identity = 2;
		else if (i == 1)
			cell->lai.lac = 2;
		assert(establish(i < 2 ? RR_EST_CAUSE_OTHER_SDCCH : RR_EST_CAUSE_EMERGENCY) == 0);
		assert(!osmo_timer_pending(&ms.rrlayer.t3122));
	}
}

/* The special access classes count at home (11 to 15) and in the home country (12 to 14). */
static void test_access_classes(void) {
	static const struct {
		uint16_t mcc, mnc, classes, barred;
		bool emergency, allowed;
	} cases[] = {
	        {262, 1, 0x0801, 0x0001, false, true},  {262, 2, 0x0801, 0x0001, false, false},
	        {262, 2, 0x8001, 0x0001, false, false}, {262, 2, 0x1001, 0x0001, false, true},
	        {208, 1, 0x1001, 0x0001, false, false}, {208, 1, 0x1001, 0x0002, false, true},
	        /* Bit 10 bars emergency calls of the ordinary classes, and only it does. */
	        {262, 1, 0x0001, 0x0400, true, false},  {262, 1, 0x0001, 0x0001, true, true},
	        {262, 1, 0x0801, 0x0400, true, true},   {262, 1, 0x0801, 0x0c00, true, false},
	        {208, 1, 0x1001, 0x0400, true, false},
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		request_channel(10, false, 0);
		ms.cellsel.state = GSM322_C3_CAMPED_NORMALLY;
		strcpy(ms.subscr.imsi, "262010000000001");
		ms.subscr.acc_class = cases[i].classes;
		ms.cellsel.sel_si.class_barr = cases[i].barred;
		ms.cellsel.sel_cgi.lai.plmn = (struct osmo_plmn_id){.mcc = cases[i].mcc, .mnc = cases[i].mnc};
		assert(establish(cases[i].emergency ? RR_EST_CAUSE_EMERGENCY : RR_EST_CAUSE_OTHER_SDCCH) ==
		       (cases[i].allowed ? 0 : RR_REL_CAUSE_NOT_AUTHORIZED));
	}
}

/* The end of a connection for MM: the message, its cause, and what the cell selection was told. */
static void ends(uint32_t type, uint8_t cause, bool lost) {
	struct msgb *msg = msgb_dequeue(&ms.mmlayer.rr_upqueue);
	const struct gsm48_rr_hdr *h = (void *)msg->data;

	assert(h->msg_type == type && h->cause == cause && ms.rrlayer.state == GSM48_RR_ST_IDLE);
	assert(idle.events == 1 && idle.lost == lost && idle.lost_first == lost && !link_lost);
	msgb_free(msg);
	assert(!msgb_dequeue(&ms.mmlayer.rr_upqueue));
}

static void connection(void) {
	dedicated();
	memset(&idle, 0, sizeof(idle));
}

/* Layer 2's failure, which RR answers with a local release. */
static void layer2_fails(uint8_t link_id, uint8_t cause) {
	struct msgb *msg = gsm48_l3_msgb_alloc();
	struct abis_rsl_rll_hdr *rllh = (void *)msgb_put(msg, sizeof(*rllh) + 3);

	memset(rllh, 0, sizeof(*rllh));
	rllh->link_id = link_id;
	memcpy(rllh->data, (uint8_t[]){RSL_IE_RLM_CAUSE, 1, cause}, 3);
	msg->l2h = (void *)rllh;
	gsm48_rr_mdl_error_ind(&ms, msg);
	msgb_free(msg);
}

static void test_link_timeout(void) {
	connection();
	struct lapd_datalink *main = &ms.lapdm_channel.lapdm_dcch.datalink[DL_SAPI0].dl;

	/* An unsuccessful SABM already has a release indication on its way. */
	main->state = LAPD_STATE_IDLE;
	layer2_fails(0, RLL_CAUSE_T200_EXPIRED);
	assert(ms.rrlayer.state == GSM48_RR_ST_DEDICATED && !msgb_dequeue(&ms.mmlayer.rr_upqueue));

	/* An SMS link on the SACCH can fail while the call continues. */
	main->state = LAPD_STATE_MF_EST;
	ms.rrlayer.sapi3_state = GSM48_RR_SAPI3ST_ESTAB;
	ms.rrlayer.sapi3_link_id = 0x43;
	ms.lapdm_channel.lapdm_acch.datalink[DL_SAPI3].dl.state = LAPD_STATE_TIMER_RECOV;
	layer2_fails(0x43, RLL_CAUSE_T200_EXPIRED);
	struct msgb *msg = msgb_dequeue(&ms.mmlayer.rr_upqueue);
	assert(msg);
	const struct gsm48_rr_hdr *h = (void *)msg->data;
	assert(h->msg_type == GSM48_RR_ABORT_IND && h->sapi == 3);
	msgb_free(msg);
	assert(ms.rrlayer.state == GSM48_RR_ST_DEDICATED && !idle.events);
	assert(ms.rrlayer.sapi3_state == GSM48_RR_SAPI3ST_IDLE);

	main->state = LAPD_STATE_TIMER_RECOV;
	layer2_fails(0, RLL_CAUSE_T200_EXPIRED);
	assert(seen.prim == RSL_MT_REL_REQ);
	ends(GSM48_RR_ABORT_IND, RR_REL_CAUSE_LINK_FAILURE, true);
}

/* An assignment that waits for its starting time has no channel to go back to yet: the old one's end
 * is the connection's. */
static void test_assignment_released(void) {
	static const uint8_t start[] = {GSM48_IE_START_TIME, 1150 % 51 >> 3, (1150 % 51 & 7) << 5 | 1150 % 26};

	for (int stale = 0; stale < 2; stale++) {
		/* Layer 2 fails. */
		connection();
		if (stale)
			ms.rrlayer.cd_last = (struct gsm48_rr_cd){.chan_nr = 0x49, .arfcn = 99};
		assignment(start, sizeof(start));
		assert(ms.rrlayer.modify_state == GSM48_RR_MOD_ASSIGN);
		osmo_timer_schedule(&ms.rrlayer.t_starting, 1, 0);
		layer2_fails(0, RLL_CAUSE_SEQ_ERR);
		confirm(gsm48_rr_rel_cnf);
		assert(!seen.dm_est && seen.prim == RSL_MT_REL_REQ);
		ends(GSM48_RR_REL_IND, RR_REL_CAUSE_LINK_FAILURE, true);
		assert(!ms.rrlayer.modify_state && !osmo_timer_pending(&ms.rrlayer.t_starting));

		/* The network releases it. */
		connection();
		if (stale)
			ms.rrlayer.cd_last = (struct gsm48_rr_cd){.chan_nr = 0x49, .arfcn = 99};
		assignment(start, sizeof(start));
		osmo_timer_schedule(&ms.rrlayer.t_starting, 1, 0);
		confirm(gsm48_rr_rel_ind);
		assert(!seen.dm_est && ms.rrlayer.state == GSM48_RR_ST_REL_PEND);
		assert(!ms.rrlayer.modify_state && !osmo_timer_pending(&ms.rrlayer.t_starting));
		struct msgb *msg = msgb_dequeue(&ms.mmlayer.rr_upqueue);

		assert(((struct gsm48_rr_hdr *)msg->data)->cause == RR_REL_CAUSE_NORMAL);
		msgb_free(msg);
		osmo_timer_del(&ms.rrlayer.t_rel_wait);
	}

	/* Once it has left the old channel, it goes back there. */
	for (int released = 0; released < 2; released++) {
		connection();
		assignment(NULL, 0);
		confirm(gsm48_rr_susp_cnf_dedicated);
		confirm(released ? gsm48_rr_rel_ind : gsm48_rr_rel_cnf);
		assert(seen.dm_est == 2 && seen.arfcn == 30 && ms.rrlayer.modify_state == GSM48_RR_MOD_ASSIGN_RESUME);
		failure(RSL_MT_RECON_REQ, 0x2f, GSM48_RR_CAUSE_PROT_ERROR_UNSPC);
	}
}

/* MM re-establishes a call only when the link was lost. */
static void test_link_lost(void) {
	uint8_t release[] = {0x06, GSM48_MT_RR_CHAN_REL, 0};

	connection();
	ms.rrlayer.est_cause = RR_EST_CAUSE_LOC_UPD;
	assert(gsm48_rr_los(&ms) == 0 && seen.prim == RSL_MT_REL_REQ);
	confirm(gsm48_rr_rel_cnf);
	ends(GSM48_RR_REL_IND, RR_REL_CAUSE_LOST_SIGNAL, true);
	assert(!idle.same_cell);

	/* The next connection has nothing of it. */
	connection();
	ms.rrlayer.est_cause = RR_EST_CAUSE_LOC_UPD;
	receive(gsm48_rr_rx_chan_rel, release, sizeof(release));
	confirm(gsm48_rr_rel_cnf);
	ends(GSM48_RR_REL_IND, RR_REL_CAUSE_NORMAL, false);
	assert(idle.same_cell);

	/* The signal goes while the network's release is under way. */
	connection();
	receive(gsm48_rr_rx_chan_rel, release, sizeof(release));
	gsm48_rr_los(&ms);
	confirm(gsm48_rr_rel_cnf);
	ends(GSM48_RR_REL_IND, RR_REL_CAUSE_NORMAL, false);

	/* Layer 2 gives up. */
	connection();
	layer2_fails(0, RLL_CAUSE_SEQ_ERR);
	ends(GSM48_RR_ABORT_IND, RR_REL_CAUSE_LINK_FAILURE, true);

	/* The channel to come back to after a failed assignment or handover is gone too. */
	for (int i = 0; i < 4; i++) {
		connection();
		ms.rrlayer.modify_state = i & 1 ? GSM48_RR_MOD_HANDO_RESUME : GSM48_RR_MOD_ASSIGN_RESUME;
		confirm(i & 2 ? gsm48_rr_rel_ind : gsm48_rr_rel_cnf);
		ends(GSM48_RR_REL_IND, RR_REL_CAUSE_LINK_FAILURE, true);
		assert(!ms.rrlayer.modify_state);
	}
}

/* The channel request after a lost connection on this channel, in a cell with this NECI. */
static uint8_t request_after(uint8_t chan_nr, uint8_t neci, uint8_t mask) {
	struct msgb *msg = gsm48_rr_msgb_alloc(GSM48_RR_EST_REQ);

	connection();
	ms.rrlayer.cd_now.chan_nr = chan_nr;
	gsm48_rr_los(&ms);
	confirm(gsm48_rr_rel_cnf);
	msgb_free(msgb_dequeue(&ms.mmlayer.rr_upqueue));
	assert(ms.rrlayer.state == GSM48_RR_ST_IDLE);
	request_channel(10, false, 0);
	ms.rrlayer.state = GSM48_RR_ST_IDLE;
	ms.cellsel.state = GSM322_C3_CAMPED_NORMALLY;
	ms.subscr.acc_class = 1;
	si.neci = neci;
	((struct gsm48_rr_hdr *)msg->data)->cause = RR_EST_CAUSE_REESTAB_TCH_F;
	msg->l3h = msgb_put(msg, 2);
	assert(gsm48_rr_est_req(&ms, msg) == 0 && ms.rrlayer.state == GSM48_RR_ST_CONN_PEND);
	msgb_free(msg);
	assert(ms.rrlayer.chan_req_mask == mask);
	return ms.rrlayer.chan_req_val;
}

/* TS 44.018, table 9.1.8.1. */
static void test_reestablishment_request(void) {
	assert(request_after(0x0a, 0, 0x1f) == 0xc0);
	assert(request_after(0x0a, 1, 0x1f) == 0xc0);
	assert(request_after(0x12, 0, 0x1f) == 0xc0);
	assert(request_after(0x12, 1, 0x03) == 0x68);
	assert(request_after(0x1a, 1, 0x03) == 0x68);
	assert(request_after(0x41, 1, 0x1f) == 0xc0);

	/* An emergency call without service comes back on any cell, unless the cell bars those. */
	for (unsigned int barred = 0; barred < 2; barred++) {
		request_channel(10, false, 0);
		ms.subscr.acc_class = 1;
		ms.cellsel.state = GSM322_C7_CAMPED_ANY_CELL;
		ms.cellsel.sel_si.class_barr = barred ? 0x0400 : 0x0001;
		assert(establish(RR_EST_CAUSE_REESTAB_TCH_F) == (barred ? RR_REL_CAUSE_NOT_AUTHORIZED : 0));
		assert(establish(RR_EST_CAUSE_ORIG_TCHF) == RR_REL_CAUSE_EMERGENCY_ONLY);
	}
}

/* A connection as MM asks for it, with its link up. */
static void link_up(bool registered, bool early_classmark) {
	dedicated();
	packet_registered = registered;
	memset(&packet, 0, sizeof(packet));
	gsm_support_init(&ms);
	ms.support.es_ind = 1;
	si.ecsm = early_classmark;
	ms.rrlayer.state = GSM48_RR_ST_CONN_PEND;
	ms.rrlayer.rr_est_req = 1;
	confirm(gsm48_rr_estab_cnf);
	assert(ms.rrlayer.state == GSM48_RR_ST_DEDICATED);
}

static void released(void) {
	new_rr_state(&ms.rrlayer, GSM48_RR_ST_IDLE);
	assert(packet.overs == 1);
}

static void test_suspension(void) {
	static const uint8_t request[] = {0x06, 0x34, 0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa};
	static const struct {
		uint8_t data[6], len;
		bool resumed;
	} releases[] = {
	        {{0x06, GSM48_MT_RR_CHAN_REL, 0, 0xc1}, 4, true},
	        {{0x06, GSM48_MT_RR_CHAN_REL, 0, 0xc0}, 4, false},
	        {{0x06, GSM48_MT_RR_CHAN_REL, 0}, 3, false},
	};

	link_up(false, false);
	assert(!seen.messages);
	link_up(false, true);
	assert(seen.messages == 1 && seen.l3[1] == GSM48_MT_RR_CLSM_CHG);
	link_up(true, true);
	assert(seen.messages == 2 && seen.prim == RSL_MT_DATA_REQ); /* the classmark first */
	assert(seen.len == sizeof(request) && !memcmp(seen.l3, request, sizeof(request)));

	for (unsigned int i = 0; i < ARRAY_SIZE(releases); i++) {
		link_up(true, false);
		receive(gsm48_rr_rx_chan_rel, releases[i].data, releases[i].len);
		assert(!packet.overs);
		released();
		assert(packet.resumed == releases[i].resumed);
	}
	/* The answer of the connection before is not this one's. */
	link_up(true, false);
	receive(gsm48_rr_rx_chan_rel, releases[0].data, releases[0].len);
	released();
	link_up(true, false);
	released();
	assert(!packet.resumed);
}

int main(void) {
	msgb_talloc_ctx_init(NULL, 0);
	osmo_init_logging2(NULL, &log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	test_support();
	test_classmark();
	test_assignment_fails();
	test_assignment_refused();
	test_repetition();
	test_burst_spread();
	test_assignment_wait();
	test_access_fails();
	test_reject_wait();
	test_access_classes();
	test_assignment_released();
	test_link_timeout();
	test_link_lost();
	test_reestablishment_request();
	test_handover_refused();
	test_handover_not_synchronised();
	test_handover_synchronised();
	test_handover_optional_access();
	test_handover_fails();
	test_handover_released();
	test_handover_hopping();
	test_handover_starting_time();
	test_handover_cipher();
	test_handover_then_idle();
	test_starting_time();
	test_assignment_hopping();
	test_assignment_hopping_arfcn_0();
	test_cipher();
	test_suspension();
	return 0;
}
