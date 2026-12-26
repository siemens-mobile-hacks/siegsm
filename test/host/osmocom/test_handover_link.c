/* SPDX-License-Identifier: MIT */
/*
 * A handover with the real layer 2: RR's messages go through LAPDm, and the frames it sends are
 * read here as the network would. Layer 1 is played, the time is set by hand.
 */
#include <assert.h>
#include <string.h>
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/l1ctl.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/timer.h>
#include <osmocom/gsm/lapdm.h>
#include <siegsm/gsm_l1.h>
#include <siegsm/l23/osmo_l1ctl_inproc.h>

static unsigned int channels, released, steps[5];
static uint16_t carrier;

#define l1ctl_tx_dm_est_req_h0(ms, arfcn, ...) (channels++, carrier = (arfcn), 0)
#define l1ctl_tx_crypto_req(ms, chan, algo, key, len) 0
#define l1ctl_tx_dm_rel_req(ms) ((void)released++, 0)
#define l1ctl_tx_reset_req(ms, type) 0
#define l1ctl_tx_param_req(ms, ta, power) 0
#define l1ctl_tx_neigh_pm_req(ms, n, arfcns) 0
#define gsm322_c_event record_event
#include "gsm48_rr.c"
#undef gsm322_c_event

int record_event(struct osmocom_ms *ms, struct msgb *msg) {
	(void)ms;
	(void)msg;
	return 0;
}

struct l23_global_config l23_cfg;
struct llist_head ms_list;
void *l23_ctx;
char *config_dir;
int (*l23_app_start)(void), (*l23_app_work)(void), (*l23_app_exit)(void);
int quit;

void osmo_l23_gprs_circuit_access(struct osmocom_ms *m) { (void)m; }
bool osmo_l23_gprs_suspend(struct osmocom_ms *m, uint8_t request[11]) { (void)m; (void)request; return false; }
void osmo_l23_gprs_circuit_over(struct osmocom_ms *m, bool resumed) { (void)m; (void)resumed; }

int gsm_l1_tch_quality(void) {
	return -1;
}

int gsm_l1_tch_rxlev(void) {
	return -1;
}

int osmo_l1ctl_handover(const struct osmo_l1ctl_handover *req) {
	steps[req->step]++;
	return 0;
}

#define FACCH 0x0a
#define SDCCH 0x41
#define SABM  0x3f
#define UA    0x73
#define UI    0x03

static struct osmocom_ms ms;
static struct gsm48_sysinfo si;
static struct {
	uint8_t frame[23];
	uint16_t carrier;
	unsigned int count;
} air; /* the last frame of the main link */

static int transmit(struct osmo_prim_hdr *oph, void *ctx) {
	struct osmo_phsap_prim *pp = (struct osmo_phsap_prim *)oph;
	struct msgb *msg = oph->msg;

	(void)ctx;
	if (oph->primitive == PRIM_PH_DATA && !(pp->u.data.link_id & 0x40)) {
		assert(msg->len == sizeof(air.frame));
		memcpy(air.frame, msg->data, msg->len);
		air.carrier = carrier;
		air.count++;
	}
	msgb_free(msg);
	return 0;
}

/* A downlink frame on the main link, and what RR makes of it. */
static void receive(uint8_t control, const uint8_t *l3, size_t len) {
	struct osmo_phsap_prim pp = {0};
	struct msgb *msg = msgb_alloc_headroom(128, 64, "downlink");
	uint8_t *frame = msgb_put(msg, 23);

	memset(frame, 0x2b, 23);
	frame[0] = (control & 0xEF) == (UA & 0xEF) ? 0x01 : 0x03;
	frame[1] = control;
	frame[2] = len << 2 | 1;
	memcpy(frame + 3, l3, len);
	msg->l2h = frame;
	osmo_prim_init(&pp.oph, SAP_GSM_PH, PRIM_PH_DATA, PRIM_OP_INDICATION, msg);
	pp.u.data.chan_nr = ms.rrlayer.cd_now.chan_nr;
	lapdm_phsap_up(&pp.oph, &ms.lapdm_channel.lapdm_dcch);
	gsm48_rsl_dequeue(&ms);
}

static void pass(unsigned int ms_time) {
	for (unsigned int i = 0; i < ms_time; i += 10) {
		osmo_gettimeofday_override_add(0, 10000);
		osmo_timers_prepare();
		osmo_timers_update();
		gsm48_rsl_dequeue(&ms);
	}
}

static void event(uint8_t type) {
	const struct osmo_l1ctl_handover_ind ind = {.event = type, .fn = 5000};

	gsm48_rr_handover_ind(&ms, &ind);
	gsm48_rsl_dequeue(&ms);
}

/* The next frame of the phone's: an I frame with this message. */
static void expect_message(uint8_t type, uint8_t cause, uint16_t on) {
	assert(!(air.frame[1] & 1) && air.frame[3] == GSM48_PDISC_RR);
	assert(air.frame[4] == type && air.frame[5] == cause && air.carrier == on);
}

static void to_mm(void) {
	struct msgb *msg = gsm48_rr_msgb_alloc(GSM48_RR_DATA_REQ);
	static const uint8_t cc[] = {0x03, 0x2d}; /* DISCONNECT, as MM would hand it down */

	msg->l3h = msgb_put(msg, sizeof(cc));
	memcpy(msg->l3h, cc, sizeof(cc));
	gsm48_rr_downmsg(&ms, msg);
}

static void connected(void) {
	static const int dcch[_NR_DL_SAPI] = {1000, 1000}, acch[_NR_DL_SAPI] = {2000, 2000};
	struct gsm48_rrlayer *rr = &ms.rrlayer;

	if (ms.rrlayer.ms) {
		lapdm_channel_exit(&ms.lapdm_channel);
		gsm48_rr_exit(&ms);
	}
	memset(&ms, 0, sizeof(ms));
	memset(&si, 0, sizeof(si));
	memset(steps, 0, sizeof(steps));
	memset(&air, 0, sizeof(air));
	channels = released = 0;
	ho.step = HO_NONE;
	lapdm_channel_init3(&ms.lapdm_channel, LAPDM_MODE_MS, dcch, acch, GSM_LCHAN_SDCCH, NULL);
	lapdm_channel_set_l1(&ms.lapdm_channel, transmit, &ms);
	gsm48_rr_init(&ms);
	INIT_LLIST_HEAD(&ms.mmlayer.rr_upqueue);
	ms.cellsel.si = &si;
	ms.cellsel.arfcn = ms.cellsel.arfci = carrier = 30;
	ms.cellsel.ccch_state = GSM322_CCCH_ST_DATA;
	ms.cellsel.list[30].sysinfo = &si;
	memset(ms.settings.freq_map, 0xff, sizeof(ms.settings.freq_map));
	ms.settings.full_v1 = 1;
	rr->state = GSM48_RR_ST_CONN_PEND;
	rr->cd_now.chan_nr = SDCCH;
	rr->cd_now.arfcn = 30;
	rr->rr_est_msg = NULL;
	gsm48_rr_set_link_timers(&ms, SDCCH);

	struct msgb *msg = gsm48_l3_msgb_alloc();
	static const uint8_t first[] = {0x05, 0x24, 0x01};

	memcpy(msgb_put(msg, sizeof(first)), first, sizeof(first));
	gsm48_send_rsl(&ms, RSL_MT_EST_REQ, msg, 0);
	assert(air.frame[1] == SABM);
	receive(UA, first, sizeof(first));
	assert(rr->state == GSM48_RR_ST_DEDICATED);
}

/* To a TCH/F of carrier 63 in cell 62, by a message in the link's first I frame. */
static void command(void) {
	uint8_t data[] = {0x06, GSM48_MT_RR_HANDO_CMD, 0, 62, FACCH, 3 << 5, 63, 0x77, 0x05};
	unsigned int frames;

	receive(0x00, data, sizeof(data));
	assert(steps[GSM_L1_HANDOVER_SYNC] == 1);
	frames = air.count;
	pass(3000);
	assert(air.count == frames); /* the suspended link is silent */
}

static void test_success(void) {
	static const uint8_t information[] = {0x06, GSM48_MT_RR_HANDO_INFO, 9};

	connected();
	command();
	to_mm();
	event(GSM_L1_HANDOVER_FOUND);
	event(GSM_L1_HANDOVER_STARTED);
	pass(100);
	assert(carrier == 63 && air.frame[1] != SABM);
	receive(UI, information, sizeof(information));
	assert(steps[GSM_L1_HANDOVER_ADVANCE] == 1);
	assert(air.frame[1] == SABM && air.frame[2] == 1 && air.carrier == 63);
	receive(UI, information, sizeof(information)); /* the network repeats it */
	assert(steps[GSM_L1_HANDOVER_ADVANCE] == 1);
	receive(UA, NULL, 0);
	expect_message(GSM48_MT_RR_HANDO_COMPL, 0, 63);
	assert(steps[GSM_L1_HANDOVER_KEEP] == 1);
	/* What waited comes after it. */
	receive(0x21, NULL, 0);
	assert(!(air.frame[1] & 1) && air.frame[3] == 0x03 && (air.frame[4] & 0x3f) == 0x2d && air.carrier == 63);
	pass(300);
	assert(!released && ms.rrlayer.state == GSM48_RR_ST_DEDICATED);
}

static void resumed_on_old(uint8_t cause) {
	assert(steps[GSM_L1_HANDOVER_RETURN] == 1 && carrier == 30);
	assert(air.frame[1] == SABM && air.carrier == 30);
	receive(UA, NULL, 0);
	expect_message(GSM48_MT_RR_HANDO_FAIL, cause, 30);
	receive(0x21, NULL, 0);
	assert(!(air.frame[1] & 1) && air.frame[3] == 0x03 && air.carrier == 30);
	assert(!released && ms.rrlayer.state == GSM48_RR_ST_DEDICATED && !ms.rrlayer.modify_state);
}

static void test_failures(void) {
	static const uint8_t information[] = {0x06, GSM48_MT_RR_HANDO_INFO, 9};

	/* Not found. */
	connected();
	command();
	to_mm();
	event(GSM_L1_HANDOVER_FAILED);
	resumed_on_old(0);

	/* Layer 1 never says a word: the phone's own limit. */
	connected();
	command();
	to_mm();
	pass(2100);
	resumed_on_old(0);

	/* No answer to the access bursts: 320 ms after the first. */
	connected();
	command();
	to_mm();
	event(GSM_L1_HANDOVER_FOUND);
	event(GSM_L1_HANDOVER_STARTED);
	pass(300);
	assert(!steps[GSM_L1_HANDOVER_RETURN]);
	pass(40);
	resumed_on_old(3);

	/* The new channel's link doesn't come up: layer 2 gives up after its repetitions. */
	connected();
	command();
	to_mm();
	event(GSM_L1_HANDOVER_FOUND);
	receive(UI, information, sizeof(information));
	assert(air.carrier == 63);
	pass(2000);
	resumed_on_old(8);
}

/* Neither channel answers: the connection ends, and the phone is silent. */
static void test_both_gone(void) {
	connected();
	command();
	event(GSM_L1_HANDOVER_FAILED);
	assert(carrier == 30);
	pass(12000);
	assert(ms.rrlayer.state == GSM48_RR_ST_IDLE && released);
	/* MM hears of a lost link, not of a release. */
	struct msgb *msg;
	uint8_t cause = 0;
	while ((msg = msgb_dequeue(&ms.mmlayer.rr_upqueue))) {
		cause = ((struct gsm48_rr_hdr *)msg->data)->cause;
		msgb_free(msg);
	}
	assert(cause == RR_REL_CAUSE_LINK_FAILURE);
	unsigned int frames = air.count;

	pass(5000);
	assert(air.count == frames);
}

/* A hang-up on the way ends at once, without a DISC nobody hears. */
static void test_abort(void) {
	for (int at = 0; at < 2; at++) {
		struct msgb *msg = gsm48_rr_msgb_alloc(GSM48_RR_ABORT_REQ);

		connected();
		command();
		if (at)
			event(GSM_L1_HANDOVER_FOUND);
		unsigned int frames = air.count;

		gsm48_rr_downmsg(&ms, msg);
		gsm48_rsl_dequeue(&ms);
		assert(ms.rrlayer.state == GSM48_RR_ST_IDLE && released == 1);
		pass(5000);
		assert(air.count == frames);
	}
}

int main(void) {
	osmo_gettimeofday_override = true;
	osmo_init_logging2(NULL, &log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	test_success();
	test_failures();
	test_both_gone();
	test_abort();
	return 0;
}
