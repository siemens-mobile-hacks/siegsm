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
#include <osmocom/core/timer.h>
#include <osmocom/bb/common/l1ctl.h>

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
} seen;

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
#define l1ctl_tx_crypto_req(ms, chan, algo, key, len) record_crypto(algo, key, len)
#define l1ctl_tx_dm_rel_req(ms) ((void)seen.dm_rel++, 0)
#define l1ctl_tx_reset_req(ms, type) 0
#define l1ctl_tx_param_req(ms, ta, power) 0
#define l1ctl_tx_data_req(ms, msg, chan, link) (msgb_free(msg), 0)
#define gsm322_access_failed record_access_failed
#include "gsm48_rr.c"
#undef gsm322_access_failed
#undef osmo_timer_schedule

struct l23_global_config l23_cfg;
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
	ms.cellsel.arfcn = 30;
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
	/* No answer on the new channel: layer 2 gives up. */
	confirm(gsm48_rr_rel_cnf);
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

static void test_handover_refused(void) {
	/* Cell 62, colour code 0; TCH/F on timeslot 2; reference; power command. */
	static const uint8_t data[] = {0x06, GSM48_MT_RR_HANDO_CMD, 0x00, 62, 0x0a, 0x00, 62, 0x77, 0x05};

	dedicated();
	receive(gsm48_rr_rx_hando_cmd, data, sizeof(data));
	failure(RSL_MT_DATA_REQ, 0x28, 0x08);
	assert(seen.messages == 1 && !seen.dm_rel && !seen.dm_est);
	assert(ms.rrlayer.modify_state == GSM48_RR_MOD_NONE);
	assert(ms.rrlayer.state == GSM48_RR_ST_DEDICATED && ms.rrlayer.cd_now.arfcn == 30);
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
	test_handover_refused();
	test_starting_time();
	test_cipher();
	test_suspension();
	return 0;
}
