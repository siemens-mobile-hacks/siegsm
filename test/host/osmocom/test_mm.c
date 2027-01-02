/* SPDX-License-Identifier: MIT */
/* Location updating (TS 24.008 4.4): failures, refusals and T3212, through MM's event table. */
#include <assert.h>
#include <string.h>
#include <osmocom/core/application.h>
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/osmocom_data.h>
static int record_rr(struct osmocom_ms *ms, struct msgb *msg);
static int count_loci(struct osmocom_ms *ms);
#define mobile_prim_ntfy_mm_status ignore_mm_status
#define l23_vty_ms_notify ignore_notify
#define gsm_subscr_write_loci count_loci
#define gsm48_rr_downmsg record_rr
#define gsm48_rr_enc_cm2 no_classmark
#define SIEGSM_INPROC 1
#include "gsm48_mm.c"

void *l23_ctx;
int (*l23_app_start)(void), (*l23_app_work)(void), (*l23_app_exit)(void);
LLIST_HEAD(ms_list);
char *config_dir;
int quit;
struct l23_global_config l23_cfg;
void mobile_prim_ntfy_mm_status(struct osmocom_ms *ms, int state, int sub, int old) {}
void l23_vty_ms_notify(struct osmocom_ms *ms, const char *fmt, ...) {}
int gsm48_rr_enc_cm2(struct osmocom_ms *ms, struct gsm48_classmark2 *cm, uint16_t arfcn) { return 0; }
static unsigned loci_writes;
static int count_loci(struct osmocom_ms *ms) { loci_writes++; return 0; }
static unsigned sim_detached;
void osmo_l23_sim_detached(void) { sim_detached++; }
/* GMM's answers: does it register the MS for MM too? */
static bool gmm_updates, gmm_detaches;
static unsigned asked_periodic;
bool osmo_l23_gprs_updates_mm(struct osmocom_ms *ms, bool periodic) {
	asked_periodic += periodic;
	return gmm_updates;
}
bool osmo_l23_gprs_detaches_mm(struct osmocom_ms *ms) { return gmm_detaches; }
void osmo_l23_time_rx(const uint8_t *ies, size_t len) { (void)ies; (void)len; }

static struct osmocom_ms *phone;
static struct gsm48_mmlayer *mm;
static struct gsm322_cellsel *cs;
static struct gsm_subscriber *sim;
static unsigned requests, aborts, services, detaches;
static uint8_t lupd_type;

#define HOUR 3600

static int record_rr(struct osmocom_ms *ms, struct msgb *msg) {
	struct gsm48_rr_hdr *rr = (void *)msg->data;
	struct gsm48_hdr *gh = (void *)(msg->data + sizeof(*rr));

	if (rr->msg_type == GSM48_RR_ABORT_REQ) {
		aborts++;
	} else {
		assert(rr->msg_type == GSM48_RR_EST_REQ || rr->msg_type == GSM48_RR_DATA_REQ);
		if (gh->msg_type == GSM48_MT_MM_CM_SERV_REQ) {
			services++;
		} else if (gh->msg_type == GSM48_MT_MM_IMSI_DETACH_IND) {
			detaches++;
		} else {
			assert(rr->msg_type == GSM48_RR_EST_REQ && gh->msg_type == GSM48_MT_MM_LOC_UPD_REQUEST);
			requests++;
			lupd_type = gh->data[0] & 3;
		}
	}
	msgb_free(msg);
	return 0;
}

static void event(int type) { gsm48_mm_ev(phone, type, NULL); }

static void rr_message(int (*handler)(struct osmocom_ms *, struct msgb *), int type, uint8_t cause) {
	struct msgb *msg = gsm48_rr_msgb_alloc(type);

	((struct gsm48_rr_hdr *)msg->data)->cause = cause;
	handler(phone, msg);
	msgb_free(msg);
}

/* What MM told the network selection: the last event, 0 without one. */
static int selection_event(void) {
	struct msgb *msg = msgb_dequeue(&phone->plmn.event_queue);
	int type = msg ? ((struct gsm322_msg *)msg->data)->msg_type : 0;

	msgb_free(msg);
	assert(llist_empty(&phone->plmn.event_queue));
	return type;
}

/* Rounded up: some microseconds have passed already. */
static int left(struct osmo_timer_list *timer) {
	struct timeval rest;

	return osmo_timer_remaining(timer, NULL, &rest) ? 0 : (int)rest.tv_sec + (rest.tv_usec > 0);
}

static void cell(uint16_t lac, uint16_t id) {
	cs->sel_cgi.lai.plmn.mcc = 1;
	cs->sel_cgi.lai.plmn.mnc = 1;
	cs->sel_cgi.lai.lac = lac;
	cs->sel_cgi.cell_identity = id;
}

static void start(void) {
	if (phone) {
		struct osmo_timer_list *timers[] = {&mm->t3210, &mm->t3211, &mm->t3212, &mm->t3213, &mm->t3230, &mm->t3240,
		                                 &mm_waiting_timer};

		for (unsigned i = 0; i < ARRAY_SIZE(timers); i++)
			osmo_timer_del(timers[i]);
		talloc_free(phone);
	}
	phone = talloc_zero(NULL, struct osmocom_ms);
	mm = &phone->mmlayer;
	cs = &phone->cellsel;
	sim = &phone->subscr;
	memset(&lupd_failed, 0, sizeof(lupd_failed));
	mm->ms = phone;
	sim->ms = phone;
	sim->sim_valid = 1;
	strcpy(sim->imsi, "001010000000001");
	sim->acc_class = 1;
	sim->tmsi = 0x12345678;
	sim->ustate = GSM_SIM_U2_NOT_UPDATED;
	INIT_LLIST_HEAD(&sim->plmn_na);
	INIT_LLIST_HEAD(&phone->plmn.event_queue);
	INIT_LLIST_HEAD(&phone->plmn.forbidden_la);
	INIT_LLIST_HEAD(&mm->mm_conn);
	INIT_LLIST_HEAD(&mm->mmxx_upqueue);
	INIT_LLIST_HEAD(&mm->event_queue);
	INIT_LLIST_HEAD(&phone->trans_list);
	cs->state = GSM322_C3_CAMPED_NORMALLY;
	cs->selected = 1;
	cs->sel_si.t3212 = HOUR;
	phone->settings.plmn_mode = PLMN_MODE_AUTO;
	cell(1, 10);
	mm->state = GSM48_MM_ST_MM_IDLE;
	mm->substate = GSM48_MM_SST_PLMN_SEARCH;
	requests = aborts = services = detaches = loci_writes = 0;
	msgb_queue_free(&mm_waiting);
}

/* The network doesn't answer the request, and RR reports the released channel too. */
static void attempt_fails(unsigned number) {
	assert(requests == number && mm->state == GSM48_MM_ST_WAIT_RR_CONN_LUPD);
	gsm48_mm_est_loc_upd(phone, NULL);
	cs->state = GSM322_CONNECTED_MODE_1;
	event(GSM48_MM_EVENT_TIMEOUT_T3210);
	assert(aborts == number);
	rr_message(gsm48_mm_rel_loc_upd_abort, GSM48_RR_REL_IND, RR_REL_CAUSE_NORMAL);
	cs->state = GSM322_C3_CAMPED_NORMALLY;
	event(GSM48_MM_EVENT_CELL_SELECTED);
	assert(mm->state == GSM48_MM_ST_MM_IDLE && mm->substate == GSM48_MM_SST_ATTEMPT_UPDATE);
	assert(requests == number);
}

static void gave_up(void) {
	start();
	event(GSM48_MM_EVENT_CELL_SELECTED);
	for (unsigned i = 1; i <= 3; i++) {
		attempt_fails(i);
		assert(left(&mm->t3211) == 15 && !selection_event());
		osmo_timer_del(&mm->t3211);
		event(GSM48_MM_EVENT_TIMEOUT_T3211);
	}
	osmo_timer_schedule(&mm->t3212, 100, 0);
	attempt_fails(4);
	assert(!osmo_timer_pending(&mm->t3211) && left(&mm->t3212) == HOUR);
	assert(selection_event() == GSM322_EVENT_PLMN_SEARCH_START);
}

static void test_four_attempts(void) {
	gave_up();

	/* The same cell again, found by the search: nothing starts, and no second search. */
	event(GSM48_MM_EVENT_USER_PLMN_SEL);
	assert(mm->substate == GSM48_MM_SST_PLMN_SEARCH);
	event(GSM48_MM_EVENT_CELL_SELECTED);
	event(GSM48_MM_EVENT_CELL_SELECTED);
	assert(requests == 4 && !selection_event());

	/* Another cell of the area: one attempt. */
	cell(1, 11);
	event(GSM48_MM_EVENT_CELL_SELECTED);
	attempt_fails(5);
	assert(!osmo_timer_pending(&mm->t3211) && left(&mm->t3212) == HOUR);
	assert(selection_event() == GSM322_EVENT_PLMN_SEARCH_START);

	/* Another area: from the start. */
	cell(2, 20);
	event(GSM48_MM_EVENT_CELL_SELECTED);
	attempt_fails(6);
	assert(left(&mm->t3211) == 15 && !selection_event());

	/* A cell change doesn't wait for T3211. */
	cell(3, 30);
	event(GSM48_MM_EVENT_CELL_SELECTED);
	assert(requests == 7 && !osmo_timer_pending(&mm->t3211));
}

static void test_after_t3212(void) {
	gave_up();
	osmo_timer_del(&mm->t3212);
	event(GSM48_MM_EVENT_TIMEOUT_T3212);
	assert(lupd_type == 0);
	attempt_fails(5);
	assert(left(&mm->t3211) == 15 && !selection_event());

	/* T3212 ended during a search: the update follows it, once. */
	gave_up();
	event(GSM48_MM_EVENT_USER_PLMN_SEL);
	event(GSM48_MM_EVENT_TIMEOUT_T3212);
	cell(1, 12);
	event(GSM48_MM_EVENT_CELL_SELECTED);
	assert(requests == 5 && mm->state == GSM48_MM_ST_WAIT_RR_CONN_LUPD);
}

static void ask(int type, uint32_t ref, bool emergency) {
	struct msgb *msg = gsm48_mmxx_msgb_alloc(type, ref, 0, 0);

	((struct gsm48_mmxx_hdr *)msg->data)->emergency = emergency;
	gsm48_mmxx_downmsg(phone, msg);
	osmo_timers_update();
}

/* The cause that the upper layer got for its request, 0 while it has no answer. */
static int refusal(uint32_t ref) {
	struct msgb *msg = msgb_dequeue(&mm->mmxx_upqueue);
	int cause = 0;

	if (msg) {
		const struct gsm48_mmxx_hdr *h = (void *)msg->data;
		assert((h->msg_type & 0xff) == GSM48_MMXX_REL_IND && h->ref == ref);
		cause = h->cause;
		msgb_free(msg);
	}
	return cause;
}

static void one_failed(void) {
	start();
	event(GSM48_MM_EVENT_CELL_SELECTED);
	attempt_fails(1);
	assert(left(&mm->t3211) == 15);
}

static void accepted(void) {
	static const uint8_t accept[] = {5, GSM48_MT_MM_LOC_UPD_ACCEPT, 0x00, 0xf1, 0x10, 0, 1};
	struct msgb *msg = msgb_alloc(64, "accept");

	gsm48_mm_est_loc_upd(phone, NULL);
	msg->l3h = msgb_put(msg, sizeof(accept));
	memcpy(msg->l3h, accept, sizeof(accept));
	assert(!gsm48_mm_rx_loc_upd_acc(phone, msg));
	msgb_free(msg);
	assert(!services);
	rr_message(gsm48_mm_rel_other, GSM48_RR_REL_IND, RR_REL_CAUSE_NORMAL);
	osmo_timers_update();
}

/* A call, a USSD request or a message starts the update and goes on after it (EL71 A0E38140). */
static void test_user_request(void) {
	static const int types[] = {GSM48_MMCC_EST_REQ, GSM48_MMSS_EST_REQ, GSM48_MMSMS_EST_REQ};

	for (unsigned i = 0; i < 2 * ARRAY_SIZE(types); i++) {
		unsigned before = i % 2 ? 1 : 4;

		if (before == 4)
			gave_up();
		else
			one_failed();
		ask(types[i / 2], 1, false);
		assert(requests == before + 1 && mm->state == GSM48_MM_ST_WAIT_RR_CONN_LUPD);
		assert(!refusal(1) && !services && !osmo_timer_pending(&mm->t3211));
		accepted();
		assert(services == 1 && !refusal(1) && mm->state == GSM48_MM_ST_WAIT_RR_CONN_MM_CON);
		assert(llist_empty(&mm_waiting));
	}

	/* The update fails: so does the request (EL71 A0E38228). */
	gave_up();
	ask(GSM48_MMCC_EST_REQ, 1, false);
	attempt_fails(5);
	osmo_timers_update();
	assert(refusal(1) == 21 && !services && llist_empty(&mm_waiting) && requests == 5);

	/* Given up by the user meanwhile. */
	one_failed();
	ask(GSM48_MMCC_EST_REQ, 1, false);
	ask(GSM48_MMCC_REL_REQ, 1, false);
	accepted();
	assert(!services && !refusal(1) && mm->substate == GSM48_MM_SST_NORMAL_SERVICE);

	/* The update can't start here: an answer at once. */
	one_failed();
	cs->sel_si.cell_barr = 1;
	ask(GSM48_MMCC_EST_REQ, 1, false);
	assert(refusal(1) && llist_empty(&mm_waiting) && requests == 1);

	/* An emergency call needs none. */
	one_failed();
	ask(GSM48_MMCC_EST_REQ, 1, true);
	assert(services == 1 && requests == 1 && !refusal(1));
}

/* The network released a connection's channel, and the cell isn't selected again yet: a request made now
 * goes on after that. */
static void test_request_after_release(void) {
	static const int types[] = {GSM48_MMCC_EST_REQ, GSM48_MMSS_EST_REQ, GSM48_MMSMS_EST_REQ};

	for (unsigned i = 0; i < ARRAY_SIZE(types); i++) {
		one_failed();
		ask(types[i], 1, false);
		accepted();
		assert(services == 1);
		cs->state = GSM322_CONNECTED_MODE_1;
		phone->rrlayer.state = GSM48_RR_ST_DEDICATED;
		llist_first_entry(&mm->mm_conn, struct gsm48_mm_conn, list)->state = GSM48_MMXX_ST_DEDICATED;
		new_mm_state(mm, GSM48_MM_ST_MM_CONN_ACTIVE, 0);
		phone->rrlayer.state = GSM48_RR_ST_IDLE;
		rr_message(gsm48_mm_rel_other, GSM48_RR_REL_IND, RR_REL_CAUSE_NORMAL);
		msgb_queue_free(&mm->mmxx_upqueue);
		assert(mm->state == GSM48_MM_ST_MM_CONN_ACTIVE);
		ask(types[i], 2, false);
		assert(services == 1 && !refusal(2));
		cs->state = GSM322_C3_CAMPED_NORMALLY;
		event(GSM48_MM_EVENT_CELL_SELECTED);
		osmo_timers_update();
		assert(services == 2 && !refusal(2) && mm->state == GSM48_MM_ST_WAIT_RR_CONN_MM_CON);
		assert(llist_empty(&mm_waiting));
	}
}

/* Network mode I: GMM's combined procedures instead of MM's own (TS 24.008 4.7.3.2, 4.7.5.2). */
static void left_to_gmm(void) {
	start();
	gmm_updates = true;
	event(GSM48_MM_EVENT_CELL_SELECTED);
	assert(!requests && mm->state == GSM48_MM_ST_MM_IDLE && !mm->lupd_pending);
}

/* GMM updates the location for MM: the request waits for its word. */
static void test_request_during_gmm(void) {
	const struct osmo_mobile_identity tmsi = {.type = GSM_MI_TYPE_TMSI, .tmsi = 0x55667788};

	left_to_gmm();
	ask(GSM48_MMCC_EST_REQ, 1, false);
	assert(!refusal(1) && !services && !requests);
	siegsm_mm_gprs_updated(phone, &cs->sel_cgi.lai, &tmsi);
	osmo_timers_update();
	assert(services == 1 && !refusal(1));

	left_to_gmm();
	ask(GSM48_MMCC_EST_REQ, 1, false);
	siegsm_mm_gprs_refused(phone, 13);
	osmo_timers_update();
	assert(refusal(1) && !services);
	gmm_updates = false;
}

/* While a channel is set up or released, and during an update. */
static void test_request_waits_for_channel(void) {
	static const int states[] = {GSM48_MM_ST_WAIT_NETWORK_CMD, GSM48_MM_ST_WAIT_RR_CONN_MM_CON,
	                             GSM48_MM_ST_WAIT_OUT_MM_CONN, GSM48_MM_ST_WAIT_RR_CONN_LUPD};

	for (unsigned i = 0; i < 2 * ARRAY_SIZE(states); i++) {
		start();
		sim->ustate = GSM_SIM_U1_UPDATED;
		sim->imsi_attached = 1;
		sim->lai = cs->sel_cgi.lai;
		mm->state = states[i / 2];
		mm->substate = 0;
		ask(GSM48_MMCC_EST_REQ, 1, i % 2);
		assert(!services && !refusal(1));
		rr_message(gsm48_mm_rel_other, GSM48_RR_REL_IND, RR_REL_CAUSE_NORMAL);
		osmo_timers_update();
		assert(services == 1 && !refusal(1) && mm->state == GSM48_MM_ST_WAIT_RR_CONN_MM_CON);
	}

	/* Two requests: the second goes out when the first has its connection. */
	start();
	sim->ustate = GSM_SIM_U1_UPDATED;
	mm->substate = GSM48_MM_SST_NORMAL_SERVICE;
	ask(GSM48_MMCC_EST_REQ, 1, false);
	ask(GSM48_MMSMS_EST_REQ, 2, false);
	assert(services == 1);
	phone->rrlayer.state = GSM48_RR_ST_DEDICATED;
	new_mm_state(mm, GSM48_MM_ST_WAIT_OUT_MM_CONN, 0);
	gsm48_mm_rx_cm_service_acc(phone, NULL);
	osmo_timers_update();
	assert(services == 2 && mm->state == GSM48_MM_ST_WAIT_ADD_OUT_MM_CON);
}

/* What a refused call ends with, for the user's information. */
static void test_refused_service(void) {
	static const uint8_t causes[][2] = {{GSM48_REJECT_NETWORK_FAILURE, GSM48_CC_CAUSE_NETWORK_OOO},
	        {GSM48_REJECT_CONGESTION, GSM48_CC_CAUSE_SWITCH_CONG},
	        {GSM48_REJECT_SRV_OPT_NOT_SUPPORTED, GSM48_CC_CAUSE_SERV_OPT_UNAVAIL},
	        {GSM48_REJECT_SRV_OPT_TMP_OUT_OF_ORDER, GSM48_CC_CAUSE_SERV_OPT_UNAVAIL}};

	for (unsigned i = 0; i < ARRAY_SIZE(causes); i++) {
		const uint8_t reject[] = {5, GSM48_MT_MM_CM_SERV_REJ, causes[i][0]};
		struct msgb *msg = msgb_alloc(64, "reject");

		start();
		sim->ustate = GSM_SIM_U1_UPDATED;
		mm->substate = GSM48_MM_SST_NORMAL_SERVICE;
		ask(GSM48_MMCC_EST_REQ, 1, false);
		phone->rrlayer.state = GSM48_RR_ST_DEDICATED;
		new_mm_state(mm, GSM48_MM_ST_WAIT_OUT_MM_CONN, 0);
		msg->l3h = msgb_put(msg, sizeof(reject));
		memcpy(msg->l3h, reject, sizeof(reject));
		assert(!gsm48_mm_rx_cm_service_rej(phone, msg));
		msgb_free(msg);
		assert(refusal(1) == causes[i][1] && mm->state == GSM48_MM_ST_WAIT_NETWORK_CMD);
	}
}

/* Registered, and the periodic update fails. */
static void test_periodic(void) {
	start();
	sim->ustate = GSM_SIM_U1_UPDATED;
	sim->imsi_attached = 1;
	sim->lai = cs->sel_cgi.lai;
	event(GSM48_MM_EVENT_CELL_SELECTED);
	assert(!requests && mm->substate == GSM48_MM_SST_NORMAL_SERVICE && left(&mm->t3212) == HOUR);
	assert(selection_event() == GSM322_EVENT_REG_SUCCESS);
	osmo_timer_del(&mm->t3212);
	event(GSM48_MM_EVENT_TIMEOUT_T3212);
	assert(requests == 1 && lupd_type == 1);
	rr_message(gsm48_mm_rel_loc_upd_abort, GSM48_RR_REL_IND, RR_REL_CAUSE_NORMAL);
	assert(mm->substate == GSM48_MM_SST_NORMAL_SERVICE && left(&mm->t3211) == 15);
	cell(1, 11);
	event(GSM48_MM_EVENT_CELL_SELECTED);
	assert(requests == 2 && lupd_type == 1 && mm->lupd_attempt == 1);
}

static void refused(uint8_t cause) {
	uint8_t reject[] = {5, GSM48_MT_MM_LOC_UPD_REJECT, cause};
	struct msgb *msg = msgb_alloc(64, "reject");

	start();
	sim->lai.lac = 7;
	sim->key_seq = 2;
	event(GSM48_MM_EVENT_CELL_SELECTED);
	assert(requests == 1);
	gsm48_mm_est_loc_upd(phone, NULL);
	msg->l3h = msgb_put(msg, sizeof(reject));
	memcpy(msg->l3h, reject, sizeof(reject));
	gsm48_mm_rx_loc_upd_rej(phone, msg);
	msgb_free(msg);
	gsm48_mm_rel_loc_upd_rej(phone, NULL);
	assert(selection_event() == GSM322_EVENT_ROAMING_NA && !mm->lupd_pending);
	assert(sim->ustate == GSM_SIM_U3_ROAMING_NA && loci_writes == 1);
	assert(!osmo_timer_pending(&mm->t3211));
}

static void test_refused_area(void) {
	static const uint8_t keep[] = {13, 15};

	for (unsigned i = 0; i < ARRAY_SIZE(keep); i++) {
		refused(keep[i]);
		assert(gsm322_is_forbidden_la(phone, &cs->sel_cgi.lai));
		assert(sim->tmsi == 0x12345678 && sim->lai.lac == 7 && sim->key_seq == 2);
		assert(mm->substate == GSM48_MM_SST_PLMN_SEARCH);
	}
	refused(12);
	assert(gsm322_is_forbidden_la(phone, &cs->sel_cgi.lai));
	assert(sim->tmsi == GSM_RESERVED_TMSI && !sim->lai.lac && sim->key_seq == 7);
}

static void new_t3212(int rest, uint32_t value, int expected) {
	mm->t3212_value = 1;
	cs->sel_si.t3212 = value;
	if (rest)
		osmo_timer_schedule(&mm->t3212, rest, 500000);
	else
		osmo_timer_del(&mm->t3212);
	event(GSM48_MM_EVENT_SYSINFO);
	if (expected) {
		assert(left(&mm->t3212) == expected);
		return;
	}
	assert(left(&mm->t3212) >= 360 && left(&mm->t3212) <= (int)value);
	assert(left(&mm->t3212) % 360 == 0);
}

static void test_new_t3212(void) {
	start();
	mm->substate = GSM48_MM_SST_NORMAL_SERVICE;
	new_t3212(5000, HOUR, 1400);
	new_t3212(2 * HOUR, HOUR, HOUR);
	new_t3212(100, HOUR, 100);
	for (int i = 0; i < 50; i++)
		new_t3212(0, 720, 0);
}

/* The accept lists 262 07 as an equivalent of 262 01, and an emergency number. */
static void test_equivalent_networks(void) {
	static const uint8_t accept[] = {5, GSM48_MT_MM_LOC_UPD_ACCEPT, 0x62, 0xf2, 0x10, 0, 1,
		0x4a, 3, 0x62, 0xf2, 0x70, 0x34, 3, 2, 0x1f, 0x11};
	static const struct osmo_plmn_id own = {.mcc = 262, .mnc = 1}, partner = {.mcc = 262, .mnc = 7};
	static const struct { uint8_t cause; bool kept; } after[] = {{12, true}, {15, true}, {13, false}, {17, false}};

	for (unsigned i = 0; i < ARRAY_SIZE(after); i++) {
		struct msgb *msg = msgb_alloc(64, "accept");

		start();
		event(GSM48_MM_EVENT_CELL_SELECTED);
		gsm48_mm_est_loc_upd(phone, NULL);
		msg->l3h = msgb_put(msg, sizeof(accept));
		memcpy(msg->l3h, accept, sizeof(accept));
		assert(!gsm48_mm_rx_loc_upd_acc(phone, msg));
		msgb_free(msg);
		assert(sim->ustate == GSM_SIM_U1_UPDATED && siegsm_same_network(&own, &partner));
		osmo_timer_del(&mm->t3240);
		mm->lupd_rej_cause = after[i].cause;
		gsm48_mm_rel_loc_upd_rej(phone, NULL);
		assert(siegsm_same_network(&own, &partner) == after[i].kept);
	}
}

static void test_combined_update(void) {
	const struct osmo_mobile_identity tmsi = {.type = GSM_MI_TYPE_TMSI, .tmsi = 0x55667788};
	const struct osmo_mobile_identity imsi = {.type = GSM_MI_TYPE_IMSI};

	left_to_gmm();
	assert(mm->substate == GSM48_MM_SST_ATTEMPT_UPDATE);
	siegsm_mm_gprs_updated(phone, &cs->sel_cgi.lai, &tmsi);
	assert(sim->ustate == GSM_SIM_U1_UPDATED && sim->imsi_attached && sim->tmsi == 0x55667788);
	assert(sim->lai.lac == 1 && loci_writes == 1 && mm->substate == GSM48_MM_SST_NORMAL_SERVICE);
	assert(selection_event() == GSM322_EVENT_REG_SUCCESS && !requests);
	/* a periodic one: T3212 begins again */
	osmo_timer_del(&mm->t3212);
	asked_periodic = 0;
	event(GSM48_MM_EVENT_TIMEOUT_T3212);
	assert(asked_periodic == 1 && !requests && left(&mm->t3212) == HOUR);
	assert(mm->substate == GSM48_MM_SST_NORMAL_SERVICE);
	siegsm_mm_gprs_updated(phone, &cs->sel_cgi.lai, &imsi);
	assert(sim->tmsi == GSM_RESERVED_TMSI);
	msgb_free(msgb_dequeue(&phone->plmn.event_queue));
	/* lost: MM's own, at once */
	gmm_updates = false;
	siegsm_mm_gprs_update_due(phone, true);
	assert(requests == 1 && lupd_type == 0 && sim->ustate == GSM_SIM_U2_NOT_UPDATED);
}

static void test_combined_failed(void) {
	left_to_gmm();
	gmm_updates = false;
	siegsm_mm_gprs_update_due(phone, false);
	assert(requests == 1);
	/* during a connection it waits */
	left_to_gmm();
	gmm_updates = false;
	mm->state = GSM48_MM_ST_MM_CONN_ACTIVE;
	siegsm_mm_gprs_update_due(phone, true);
	assert(!requests && mm->lupd_pending);
}

static void test_combined_refused(void) {
	left_to_gmm();
	siegsm_mm_gprs_refused(phone, 13);
	assert(selection_event() == GSM322_EVENT_ROAMING_NA && sim->ustate == GSM_SIM_U3_ROAMING_NA);
	assert(gsm322_is_forbidden_la(phone, &cs->sel_cgi.lai) && sim->tmsi == 0x12345678);
	left_to_gmm();
	siegsm_mm_gprs_refused(phone, 2);
	assert(!sim->sim_valid && sim->tmsi == GSM_RESERVED_TMSI);
	gmm_updates = false;
}

static void test_combined_detach(void) {
	start();
	sim->imsi_attached = 1;
	cs->sel_si.att_allowed = 1;
	gmm_detaches = true;
	sim_detached = 0;
	mm->substate = GSM48_MM_SST_NORMAL_SERVICE;
	event(GSM48_MM_EVENT_IMSI_DETACH);
	assert(mm->state == GSM48_MM_ST_IMSI_DETACH_INIT && osmo_timer_pending(&mm->t3220) && !sim_detached);
	siegsm_mm_gprs_detached(phone);
	assert(sim_detached == 1 && !osmo_timer_pending(&mm->t3220));
	siegsm_mm_gprs_detached(phone);
	assert(sim_detached == 1);
	gmm_detaches = false;
}

/* The end of GSM in a connection on a cell without attachment: nothing to tell the network, but the
 * connection ends first, and at the latest with T3220. Then the SIM can come back. */
static void test_detach_in_connection(void) {
	static const int states[] = {GSM48_MM_ST_MM_CONN_ACTIVE, GSM48_MM_ST_PROCESS_CM_SERV_P,
	                             GSM48_MM_ST_WAIT_OUT_MM_CONN, GSM48_MM_ST_WAIT_NETWORK_CMD};

	for (unsigned i = 0; i < 3 * ARRAY_SIZE(states); i++) {
		start();
		sim->imsi_attached = 1;
		cs->sel_si.att_allowed = 0;
		sim_detached = 0;
		mm->state = states[i % ARRAY_SIZE(states)];
		mm->substate = 0;
		event(GSM48_MM_EVENT_IMSI_DETACH);
		assert(aborts == 1 && !requests && !sim_detached);
		assert(mm->state == GSM48_MM_ST_IMSI_DETACH_INIT && left(&mm->t3220) == 5);
		event(GSM48_MM_EVENT_IMSI_DETACH);
		assert(aborts == 1);
		switch (i / ARRAY_SIZE(states)) {
		case 0:
			rr_message(gsm48_mm_imsi_detach_end, GSM48_RR_REL_IND, RR_REL_CAUSE_NORMAL);
			break;
		case 1:
			osmo_timer_del(&mm->t3220);
			event(GSM48_MM_EVENT_TIMEOUT_T3220);
			break;
		case 2:
			rr_message(gsm48_mm_imsi_detach_end, GSM48_RR_ABORT_IND, RR_REL_CAUSE_LINK_FAILURE);
			break;
		}
		assert(sim_detached == 1 && !sim->sim_valid && !osmo_timer_pending(&mm->t3220));
		assert(mm->state == GSM48_MM_ST_MM_IDLE && mm->substate == GSM48_MM_SST_NO_IMSI);
		assert(selection_event() == GSM322_EVENT_SIM_REMOVE);

		sim->sim_valid = 1;
		gsm48_mmr_reg_req(phone);
		assert(selection_event() == GSM322_EVENT_SIM_INSERT);
		assert(mm->state == GSM48_MM_ST_MM_IDLE && mm->substate != GSM48_MM_SST_NO_IMSI);
	}
}

/* GSM switched off after a connection's end, the cell not camped on again: the detach goes out there. */
static void detach_before_camping(int rr_state) {
	start();
	phone->rrlayer.state = rr_state;
	sim->imsi_attached = 1;
	sim->ustate = GSM_SIM_U1_UPDATED;
	sim->lai = cs->sel_cgi.lai;
	mm->state = GSM48_MM_ST_MM_CONN_ACTIVE;
	cs->state = rr_state == GSM48_RR_ST_IDLE ? GSM322_C4_NORMAL_CELL_RESEL : GSM322_CONNECTED_MODE_1;
	cs->selected = rr_state != GSM48_RR_ST_IDLE;
	event(GSM48_MM_EVENT_IMSI_DETACH);
	assert(mm->state == GSM48_MM_ST_MM_CONN_ACTIVE && !detaches && !aborts);
	assert(!osmo_timer_pending(&mm->t3220));

	phone->rrlayer.state = GSM48_RR_ST_IDLE;
	cs->state = GSM322_C3_CAMPED_NORMALLY;
	cs->selected = 1;
	cs->sel_si.att_allowed = 1;
	event(GSM48_MM_EVENT_CELL_SELECTED);
	struct msgb *msg = msgb_dequeue(&mm->event_queue);
	assert(msg && ((struct gsm48_mm_event *)msg->data)->msg_type == GSM48_MM_EVENT_IMSI_DETACH);
	msgb_free(msg);
	event(GSM48_MM_EVENT_IMSI_DETACH);
	assert(mm->state == GSM48_MM_ST_WAIT_RR_CONN_IMSI_D && detaches == 1 && !requests);

	mm->delay_detach = 1;
	gsm48_mmr_reg_req(phone);
	assert(!mm->delay_detach);
}

static void test_release_after_detach(void) {
	start();
	sim->sim_valid = 1;
	mm->state = GSM48_MM_ST_IMSI_DETACH_INIT;
	phone->rrlayer.state = GSM48_RR_ST_DEDICATED;
	cs->state = GSM322_CONNECTED_MODE_1;
	event(GSM48_MM_EVENT_TIMEOUT_T3220);
	assert(aborts == 1 && !sim->sim_valid);

	sim->sim_valid = 1;
	struct msgb *msg = gsm48_rr_msgb_alloc(GSM48_RR_REL_IND);
	gsm48_rcv_rr(phone, msg);
	assert(sim->sim_valid);
}

int main(void) {
	osmo_init_logging2(NULL, &log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	test_four_attempts();
	test_after_t3212();
	test_user_request();
	test_request_after_release();
	test_request_during_gmm();
	test_request_waits_for_channel();
	test_refused_service();
	test_periodic();
	test_refused_area();
	test_new_t3212();
	test_equivalent_networks();
	test_combined_update();
	test_combined_failed();
	test_combined_refused();
	test_combined_detach();
	test_detach_in_connection();
	detach_before_camping(GSM48_RR_ST_IDLE);
	detach_before_camping(GSM48_RR_ST_REL_PEND);
	test_release_after_detach();
	return 0;
}
