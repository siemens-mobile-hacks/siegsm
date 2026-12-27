/* SPDX-License-Identifier: MIT */
/*
 * Call re-establishment (TS 24.008, 4.5.1.6) from the lost radio link to the call's state for the
 * user, and what follows the end of a call: the real MM, CC, call list and call glue. RR and the cell selection are played, the time
 * is set by hand.
 */
#include <assert.h>
#include <string.h>
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/mobile/gsm411_sms.h>
#include <osmocom/bb/mobile/gsm480_ss.h>
#include <osmocom/bb/mobile/gsm48_cc.h>
#include <osmocom/bb/mobile/gsm48_rr.h>
#include <osmocom/bb/mobile/mncc.h>
#include <osmocom/bb/mobile/transaction.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/timer.h>
#include "l23_call.c"

void *l23_ctx;
int (*l23_app_start)(void), (*l23_app_work)(void), (*l23_app_exit)(void);
LLIST_HEAD(ms_list);
char *config_dir;
int quit;
struct l23_global_config l23_cfg;
int gsm48_rr_upmsg(struct osmocom_ms *ms, struct msgb *msg);
int mncc_recv_internal(struct osmocom_ms *ms, int msg_type, void *arg);
void __wrap_l23_vty_ms_notify(struct osmocom_ms *ms, const char *fmt, ...) { (void)ms; (void)fmt; }
void __wrap_mobile_prim_ntfy_mm_status(struct osmocom_ms *ms, int state, int sub, int old) {
	(void)ms; (void)state; (void)sub; (void)old;
}
int __wrap_gsm_subscr_write_loci(struct osmocom_ms *ms) { (void)ms; return 0; }
void osmo_l23_sim_detached(void) {}
void osmo_l23_time_rx(const uint8_t *ies, size_t len) { (void)ies; (void)len; }
int osmo_l23_fdn_check(const char *number) { (void)number; return 0; }

static struct osmocom_ms *ms;
static struct gsm48_mmlayer *mm;

/* What MM asked RR for: how often, and the last message. */
static struct {
	unsigned int establish, data, abort;
	uint8_t cause, l3[32];
	size_t len;
} rr;

int __wrap_gsm48_rr_downmsg(struct osmocom_ms *to, struct msgb *msg) {
	const struct gsm48_rr_hdr *h = (void *)msg->data;

	assert(to == ms);
	if (h->msg_type == GSM48_RR_ABORT_REQ) {
		rr.abort++;
	} else {
		if (h->msg_type == GSM48_RR_EST_REQ) {
			rr.establish++;
			rr.cause = h->cause;
		} else {
			rr.data++;
		}
		rr.len = msg->len - sizeof(*h);
		assert(rr.len <= sizeof(rr.l3));
		memcpy(rr.l3, msg->data + sizeof(*h), rr.len);
	}
	msgb_free(msg);
	return 0;
}

static void run(void) {
	int work;

	do {
		work = 0;
		work |= gsm48_rr_dequeue(ms);
		work |= gsm48_mmxx_dequeue(ms);
		work |= gsm48_mmevent_dequeue(ms);
		work |= mncc_dequeue(ms);
		if (queue_n) {
			wake_read(&wake_oftd, OSMO_FD_READ);
			work = 1;
		}
	} while (work);
}

static void pass(unsigned int seconds) {
	for (unsigned int i = 0; i < seconds * 10; i++) {
		osmo_gettimeofday_override_add(0, 100000);
		osmo_timers_prepare();
		osmo_timers_update();
		run();
	}
}

static void from_rr(int type, uint8_t cause) {
	struct msgb *msg = gsm48_rr_msgb_alloc(type);

	((struct gsm48_rr_hdr *)msg->data)->cause = cause;
	gsm48_rr_upmsg(ms, msg);
	run();
}

static void link_message(int type, const uint8_t *l3, size_t len) {
	struct msgb *msg = gsm48_l3_msgb_alloc();
	struct gsm48_rr_hdr *h;

	msg->l3h = msgb_put(msg, len);
	memcpy(msg->l3h, l3, len);
	h = (void *)msgb_push(msg, sizeof(*h));
	memset(h, 0, sizeof(*h));
	h->msg_type = type;
	gsm48_rr_upmsg(ms, msg);
}

static void network(const uint8_t *l3, size_t len) {
	link_message(GSM48_RR_DATA_IND, l3, len);
	run();
}
#define NETWORK(...) network((const uint8_t[]){__VA_ARGS__}, sizeof((const uint8_t[]){__VA_ARGS__}))

static void selection(int event) {
	gsm48_mmevent_msg(ms, gsm48_mmevent_msgb_alloc(event));
	run();
}

/* The cell selection starts with the lost connection and finds this area. */
static void cell_found(uint16_t lac) {
	ms->cellsel.state = GSM322_C3_CAMPED_NORMALLY;
	ms->cellsel.selected = 1;
	ms->cellsel.sel_arfcn = 40;
	ms->cellsel.sel_cgi.lai = ms->subscr.lai;
	ms->cellsel.sel_cgi.lai.lac = lac;
	selection(GSM48_MM_EVENT_CELL_SELECTED);
}

static struct l23_call status(void) {
	struct l23_call c;

	assert(osmo_l23_call_status(&c) == 0);
	return c;
}

static void start(void) {
	struct gsm_trans *trans, *next;

	if (ms) {
		llist_for_each_entry_safe(trans, next, &ms->trans_list, entry)
			trans_free(trans);
		run();
		gsm48_mm_exit(ms);
		llist_del(&ms->entity);
		talloc_free(ms);
	}
	memset(&rr, 0, sizeof(rr));
	ms = talloc_zero(NULL, struct osmocom_ms);
	mm = &ms->mmlayer;
	llist_add_tail(&ms->entity, &ms_list);
	INIT_LLIST_HEAD(&ms->trans_list);
	INIT_LLIST_HEAD(&ms->plmn.event_queue);
	INIT_LLIST_HEAD(&ms->plmn.forbidden_la);
	INIT_LLIST_HEAD(&ms->subscr.plmn_na);
	ms->started = true;
	ms->subscr.ms = ms;
	ms->subscr.sim_valid = 1;
	ms->subscr.imsi_attached = 1;
	ms->subscr.acc_class = 1;
	ms->subscr.key_seq = 3;
	ms->subscr.tmsi = 0x12345678;
	ms->subscr.ustate = GSM_SIM_U1_UPDATED;
	ms->subscr.lai = (struct osmo_location_area_id){.plmn = {.mcc = 1, .mnc = 1}, .lac = 0x0102};
	strcpy(ms->subscr.imsi, "001010000000001");
	ms->settings.plmn_mode = PLMN_MODE_AUTO;
	ms->settings.cw = 1;
	gsm48_mm_init(ms);
	gsm48_cc_init(ms);
	mm->state = GSM48_MM_ST_MM_IDLE;
	mm->substate = GSM48_MM_SST_NORMAL_SERVICE;
	ms->cellsel.state = GSM322_C3_CAMPED_NORMALLY;
	ms->cellsel.selected = 1;
	ms->cellsel.sel_cgi.lai = ms->subscr.lai;
	current = other = (struct l23_call){0};
	have_ref = dial_pending = hangup_pending = link_lost = false;
	clearing_n = 0;
	app_recv = mncc_recv_internal;
	ms->mncc_entity.mncc_recv = call_recv;
	if (wake_fd < 0)
		osmo_l23_call_init();
}

/* A call of the phone's, up to the ringing at the other end. */
static void alerting(void) {
	start();
	assert(osmo_l23_call_dial("1002") == 0);
	run();
	assert(rr.establish == 1 && rr.l3[1] == GSM48_MT_MM_CM_SERV_REQ);
	ms->cellsel.state = GSM322_CONNECTED_MODE_1;
	from_rr(GSM48_RR_EST_CNF, 0);
	NETWORK(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_ACC);
	assert((rr.l3[1] & 0x3f) == GSM48_MT_CC_SETUP);
	NETWORK(0x83, GSM48_MT_CC_CALL_PROC);
	NETWORK(0x83, GSM48_MT_CC_ALERTING);
	assert(status().state == L23_CALL_ALERTING);
}

static void active(void) {
	alerting();
	NETWORK(0x83, GSM48_MT_CC_CONNECT);
	assert(status().state == L23_CALL_ACTIVE && mm->state == GSM48_MM_ST_MM_CONN_ACTIVE);
	ms->rrlayer.state = GSM48_RR_ST_DEDICATED;
	memset(&rr, 0, sizeof(rr));
}

/* A second call, taken: the first one is on hold. */
static void two_calls(void) {
	active();
	NETWORK(0x03, GSM48_MT_CC_SETUP);
	assert(status().state == L23_CALL_WAITING);
	assert(osmo_l23_call_answer() == 0);
	run();
	assert((rr.l3[1] & 0x3f) == GSM48_MT_CC_HOLD);
	NETWORK(0x83, GSM48_MT_CC_HOLD_ACK);
	assert((rr.l3[1] & 0x3f) == GSM48_MT_CC_CONNECT);
	NETWORK(0x03, GSM48_MT_CC_CONNECT_ACK);
	assert(status().state == L23_CALL_TWO);
	memset(&rr, 0, sizeof(rr));
}

/* As RR reports it: the cell selection runs by then. */
static void link_fails(int type, uint8_t cause) {
	ms->cellsel.state = GSM322_C5_CHOOSE_CELL;
	ms->cellsel.selected = 0;
	from_rr(type, cause);
}

static void lose(void) {
	link_fails(GSM48_RR_REL_IND, RR_REL_CAUSE_LOST_SIGNAL);
	assert(status().state == L23_CALL_LOST && mm->state == GSM48_MM_ST_WAIT_REEST);
	assert(!rr.establish && !rr.data);
}

static void requested(void) {
	lose();
	cell_found(0x0103);
	assert(rr.establish == 1 && !rr.data && rr.cause == RR_EST_CAUSE_REESTAB_TCH_F);
	assert(rr.l3[0] == GSM48_PDISC_MM && rr.l3[1] == GSM48_MT_MM_CM_REEST_REQ);
	assert(status().state == L23_CALL_LOST && mm->state == GSM48_MM_ST_WAIT_RR_CONN_MM_CON);
}

static void answered(void) {
	requested();
	ms->cellsel.state = GSM322_CONNECTED_MODE_1;
	from_rr(GSM48_RR_EST_CNF, 0);
	assert(status().state == L23_CALL_LOST && mm->state == GSM48_MM_ST_WAIT_OUT_MM_CONN);
	assert(!rr.data);
}

static unsigned int connections(void) {
	return llist_count(&mm->mm_conn);
}

/* All calls are over, and nothing is left that could take the phone back to the air. */
static void over(uint8_t cause) {
	struct gsm_call *call = get_call_ref(callref);
	struct l23_call c = status();

	assert(c.state == L23_CALL_ENDED && c.cause == cause && !call);
	assert(!connections() && llist_empty(&ms->trans_list));
}

static void silent(void) {
	unsigned int establish = rr.establish, data = rr.data;

	pass(60);
	assert(rr.establish == establish && rr.data == data);
}

/* The state after the attempt is that of any search: the next cell gives service again. */
static void idle_again(void) {
	assert(mm->state == GSM48_MM_ST_MM_IDLE);
	silent();
	cell_found(0x0102);
	assert(mm->state == GSM48_MM_ST_MM_IDLE && mm->substate == GSM48_MM_SST_NORMAL_SERVICE);
	silent();
	assert(osmo_l23_call_clear() == 0);
	run();
	unsigned int establish = rr.establish;
	assert(osmo_l23_call_dial("1002") == 0);
	run();
	assert(rr.establish == establish + 1);
}

static void test_success(void) {
	static const uint8_t tmsi[] = {5, 0xf4, 0x12, 0x34, 0x56, 0x78, 0x13, 0x00, 0xf1, 0x10, 0x01, 0x02};

	for (int way = 0; way < 2; way++) {
		active();
		requested();
		assert((rr.l3[2] & 0x0f) == 3 && rr.l3[3] == 3);
		assert(rr.len == 7 + sizeof(tmsi) && !memcmp(rr.l3 + 7, tmsi, sizeof(tmsi)));
		ms->cellsel.state = GSM322_CONNECTED_MODE_1;
		from_rr(GSM48_RR_EST_CNF, 0);
		if (way)
			from_rr(GSM48_RR_SYNC_IND, RR_SYNC_CAUSE_CIPHERING);
		else
			NETWORK(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_ACC);
		assert(status().state == L23_CALL_ACTIVE && !strcmp(status().number, "1002"));
		assert(mm->state == GSM48_MM_ST_MM_CONN_ACTIVE && connections() == 1);
		pass(60);
		assert(status().state == L23_CALL_ACTIVE && !rr.data && !rr.abort);

		/* The same call can be lost once more, and ended as always. */
		memset(&rr, 0, sizeof(rr));
		answered();
		NETWORK(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_ACC);
		assert(status().state == L23_CALL_ACTIVE);
		assert(osmo_l23_call_hangup() == 0);
		run();
		assert(rr.data == 1 && (rr.l3[1] & 0x3f) == GSM48_MT_CC_DISCONNECT);
		NETWORK(0x83, GSM48_MT_CC_RELEASE);
		assert(status().state == L23_CALL_ENDED);
		assert(mm->state == GSM48_MM_ST_WAIT_NETWORK_CMD);
	}
}

static void test_identity(void) {
	active();
	ms->subscr.tmsi = GSM_RESERVED_TMSI;
	requested();
	assert(rr.len == 7 + 9 && rr.l3[7] == 8 && (rr.l3[8] & 7) == GSM_MI_TYPE_IMSI);
}

static void test_layer2_failure(void) {
	active();
	link_fails(GSM48_RR_ABORT_IND, RR_REL_CAUSE_LINK_FAILURE);
	assert(status().state == L23_CALL_LOST && mm->state == GSM48_MM_ST_WAIT_REEST);
}

/* The network's own release, and a call that isn't connected, end as before. */
static void test_not_reestablished(void) {
	active();
	link_fails(GSM48_RR_REL_IND, RR_REL_CAUSE_NORMAL);
	over(16);
	cell_found(0x0102);
	assert(mm->state == GSM48_MM_ST_MM_IDLE);
	silent();

	alerting();
	memset(&rr, 0, sizeof(rr));
	link_fails(GSM48_RR_REL_IND, RR_REL_CAUSE_LOST_SIGNAL);
	over(47);
	idle_again();
}

static void test_no_cell(void) {
	active();
	lose();
	selection(GSM48_MM_EVENT_NO_CELL_FOUND);
	over(47);
	idle_again();

	/* No word at all: the phone's own limit. */
	active();
	lose();
	pass(17);
	assert(status().state == L23_CALL_LOST);
	pass(2);
	over(47);
	idle_again();

	/* Afterwards the cell of another area is one to register in. */
	active();
	lose();
	selection(GSM48_MM_EVENT_NO_CELL_FOUND);
	cell_found(0x0103);
	assert(rr.establish == 1 && rr.l3[1] == GSM48_MT_MM_LOC_UPD_REQUEST);
}

static void hang_up(void) {
	assert(osmo_l23_call_hangup() == 0);
	run();
}

static void test_hang_up(void) {
	active();
	lose();
	hang_up();
	over(16);
	idle_again();

	/* The request is on its way: the network learns that nobody wants the call any more. */
	active();
	requested();
	hang_up();
	over(16);
	ms->cellsel.state = GSM322_CONNECTED_MODE_1;
	from_rr(GSM48_RR_EST_CNF, 0);
	assert(rr.data == 1 && rr.l3[1] == GSM48_MT_MM_CM_SERV_ABORT);
	assert(mm->state == GSM48_MM_ST_WAIT_NETWORK_CMD);
	pass(11);
	assert(rr.abort == 1);

	active();
	answered();
	hang_up();
	over(16);
	assert(rr.data == 1 && rr.l3[1] == GSM48_MT_MM_CM_SERV_ABORT);
	pass(11);
	assert(rr.abort == 1);
}

static void test_refusals(void) {
	static const uint8_t causes[] = {4, 17, 22, 32, 38};

	for (unsigned int i = 0; i < sizeof(causes); i++) {
		active();
		answered();
		NETWORK(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_REJ, causes[i]);
		assert(status().state == L23_CALL_ENDED && !connections());
		assert(mm->state == GSM48_MM_ST_WAIT_NETWORK_CMD);
		pass(11); /* the network keeps the channel: it is left */
		assert(rr.abort == 1);
	}

	/* No answer. */
	active();
	answered();
	pass(14);
	assert(status().state == L23_CALL_LOST);
	pass(2);
	over(102);
	pass(11);
	assert(rr.abort == 1);

	/* No channel; the new link fails. */
	active();
	requested();
	link_fails(GSM48_RR_REL_IND, RR_REL_CAUSE_RA_FAILURE);
	over(47);
	cell_found(0x0102);
	assert(mm->state == GSM48_MM_ST_MM_IDLE);
	silent();
	active();
	answered();
	link_fails(GSM48_RR_ABORT_IND, RR_REL_CAUSE_LINK_FAILURE);
	over(47);
	cell_found(0x0102);
	assert(mm->state == GSM48_MM_ST_MM_IDLE);
	silent();
}

static void test_requests_meanwhile(void) {
	active();
	/* Already queued when the link fails. */
	assert(osmo_l23_call_dtmf("12") == 0);
	link_fails(GSM48_RR_REL_IND, RR_REL_CAUSE_LOST_SIGNAL);
	assert(osmo_l23_call_dtmf("1") == -EINVAL && osmo_l23_call_hold() == -EINVAL);
	assert(osmo_l23_call_retrieve() == -EINVAL && osmo_l23_call_join() == -EINVAL);
	assert(osmo_l23_call_dial("1003") == -EBUSY);
	struct gsm_mncc req = {.callref = callref};
	unsigned int data = rr.data;
	assert(mncc_tx_to_cc(ms, MNCC_HOLD_REQ, &req) == 0);
	run();
	pass(5);
	assert(rr.data == data && status().state == L23_CALL_LOST);
	cell_found(0x0102);
	ms->cellsel.state = GSM322_CONNECTED_MODE_1;
	from_rr(GSM48_RR_EST_CNF, 0);
	NETWORK(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_ACC);
	assert(status().state == L23_CALL_ACTIVE);
	/* Tones and hold work again. */
	assert(osmo_l23_call_dtmf("5") == 0);
	run();
	assert((rr.l3[1] & 0x3f) == GSM48_MT_CC_START_DTMF && rr.l3[3] == '5');
	NETWORK(0x83, GSM48_MT_CC_START_DTMF_ACK);
	assert(osmo_l23_call_hold() == 0);
	run();
	assert((rr.l3[1] & 0x3f) == GSM48_MT_CC_HOLD);
	NETWORK(0x83, GSM48_MT_CC_HOLD_ACK);
	assert(status().state == L23_CALL_HELD);

	/* A held call comes back held, and can be ended while it is away. */
	memset(&rr, 0, sizeof(rr));
	answered();
	NETWORK(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_ACC);
	assert(status().state == L23_CALL_HELD);
	memset(&rr, 0, sizeof(rr));
	lose();
	hang_up();
	over(16);
	idle_again();
}

static void test_two_calls(void) {
	two_calls();
	answered();
	NETWORK(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_ACC);
	assert(status().state == L23_CALL_TWO && connections() == 2);

	two_calls();
	lose();
	hang_up();
	over(16);
	idle_again();

	two_calls();
	lose();
	selection(GSM48_MM_EVENT_NO_CELL_FOUND);
	over(47);
	idle_again();

	/* The offered call ends, the connected one stays. */
	active();
	NETWORK(0x03, GSM48_MT_CC_SETUP);
	assert(status().state == L23_CALL_WAITING);
	memset(&rr, 0, sizeof(rr));
	answered();
	NETWORK(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_ACC);
	assert(status().state == L23_CALL_ACTIVE && connections() == 1);
	assert(!strcmp(status().number, "1002"));
}

/* A message's connection ends; one still asked for does too. */
static void test_other_connections(void) {
	for (int state = GSM48_MMXX_ST_CONN_PEND; state <= GSM48_MMXX_ST_DEDICATED; state++) {
		struct gsm48_mm_conn *sms;
		struct msgb *msg;
		bool told = false;

		active();
		sms = talloc_zero(NULL, struct gsm48_mm_conn);
		sms->mm = mm;
		sms->protocol = GSM48_PDISC_SMS;
		sms->ref = 99;
		sms->state = state;
		llist_add(&sms->list, &mm->mm_conn);
		if (state == GSM48_MMXX_ST_CONN_PEND)
			mm->state = GSM48_MM_ST_WAIT_ADD_OUT_MM_CON;
		msg = gsm48_rr_msgb_alloc(GSM48_RR_REL_IND);
		((struct gsm48_rr_hdr *)msg->data)->cause = RR_REL_CAUSE_LOST_SIGNAL;
		ms->cellsel.state = GSM322_C5_CHOOSE_CELL;
		gsm48_rr_upmsg(ms, msg);
		gsm48_rr_dequeue(ms);
		assert(connections() == 1 && mm->state == GSM48_MM_ST_WAIT_REEST);
		llist_for_each_entry(msg, &mm->mmxx_upqueue, list) {
			const struct gsm48_mmxx_hdr *h = (void *)msg->data;
			told |= h->msg_type == GSM48_MMSMS_REL_IND && h->ref == 99;
		}
		assert(told);
	}
}

static void test_detach(void) {
	active();
	lose();
	selection(GSM48_MM_EVENT_IMSI_DETACH);
	over(16);
	assert(mm->state == GSM48_MM_ST_MM_IDLE && !ms->subscr.sim_valid);
	silent();
}

static bool sent(uint8_t protocol, uint8_t type) {
	return (rr.l3[0] & 0x0f) == protocol && (rr.l3[1] & 0x3f) == type;
}

static void dial_as(int (*how)(const char *), const char *number) {
	assert(how(number) == 0);
	run();
	assert(status().state == L23_CALL_DIALING && !strcmp(status().number, number));
}

/* The new call, from the CM service on, whatever happens to the old one. */
static void goes_through(uint8_t setup) {
	NETWORK(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_ACC);
	assert(sent(GSM48_PDISC_CC, setup));
	uint8_t ti = rr.l3[0] | 0x80;
	NETWORK(ti, GSM48_MT_CC_CALL_PROC);
	NETWORK(ti, GSM48_MT_CC_CONNECT);
	assert(status().state == L23_CALL_ACTIVE);
}

static void channel_released(void) {
	ms->cellsel.state = GSM322_C3_CAMPED_NORMALLY;
	from_rr(GSM48_RR_REL_IND, RR_REL_CAUSE_NORMAL);
	pass(1);
}

/* END frees the phone at once (EL71 A0E2B0E0, A0EF2CD8): the next call goes out on the same channel. */
static void test_dial_after_end(void) {
	for (int way = 0; way < 2; way++) {
		active();
		hang_up();
		assert(rr.data == 1 && sent(GSM48_PDISC_CC, GSM48_MT_CC_DISCONNECT));
		assert(status().state == L23_CALL_ENDED && status().cause == 16);
		dial_as(osmo_l23_call_dial, way ? "112" : "1003");
		assert(rr.data == 3 && !rr.establish && sent(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_REQ));
		assert((rr.l3[2] & 0x0f) == (way ? 2 : 1));
		NETWORK(0x83, GSM48_MT_CC_RELEASE_COMPL);
		assert(status().state == L23_CALL_DIALING && !strcmp(status().number, way ? "112" : "1003"));
		goes_through(way ? GSM48_MT_CC_EMERG_SETUP : GSM48_MT_CC_SETUP);
		hang_up();
		NETWORK(0x83 + (rr.l3[0] & 0x70), GSM48_MT_CC_RELEASE);
		assert(!connections() && llist_empty(&ms->trans_list) && !clearing_n);
	}

	/* END while CC's word of their DISCONNECT is still queued. */
	active();
	link_message(GSM48_RR_DATA_IND, (const uint8_t[]){0x83, GSM48_MT_CC_DISCONNECT, 2, 0xe0, 0x90}, 5);
	gsm48_rr_dequeue(ms);
	gsm48_mmxx_dequeue(ms);
	assert(osmo_l23_call_hangup() == 0);
	wake_read(&wake_oftd, OSMO_FD_READ);
	run();
	assert(sent(GSM48_PDISC_CC, GSM48_MT_CC_RELEASE) && status().state == L23_CALL_ENDED);
	NETWORK(0x83, GSM48_MT_CC_RELEASE_COMPL);
	assert(!connections() && !clearing_n);

	/* END and the number before the stack's thread runs. */
	active();
	assert(osmo_l23_call_hangup() == 0);
	dial_as(osmo_l23_call_dial, "112");
	assert(sent(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_REQ));

	/* The call is over for the network too, its channel not yet. */
	for (int emergency = 0; emergency < 2; emergency++) {
		active();
		hang_up();
		NETWORK(0x83, GSM48_MT_CC_RELEASE);
		assert(mm->state == GSM48_MM_ST_WAIT_NETWORK_CMD);
		dial_as(osmo_l23_call_dial, emergency ? "112" : "1003");
		assert(rr.data == 2 && !rr.establish);
		channel_released();
		assert(rr.establish == 1 && status().state == L23_CALL_DIALING);
	}

	/* In limited service, on the channel of the emergency call before. */
	active();
	hang_up();
	ms->subscr.ustate = GSM_SIM_U3_ROAMING_NA;
	dial_as(osmo_l23_call_dial_limited, "112");
	assert(rr.data == 3 && sent(GSM48_PDISC_MM, GSM48_MT_MM_CM_SERV_REQ));
}

/* A network that doesn't answer keeps no channel open, and the ended call doesn't come back. */
static void test_end_unanswered(void) {
	active();
	hang_up();
	pass(31);
	assert(rr.data == 2 && sent(GSM48_PDISC_CC, GSM48_MT_CC_RELEASE));
	assert(status().state == L23_CALL_ENDED);
	pass(61);
	assert(!connections() && llist_empty(&ms->trans_list) && !clearing_n);
	pass(11);
	assert(rr.abort == 1 && status().state == L23_CALL_ENDED);
}

/* END before the network knew of the call. */
static void test_end_dialling(void) {
	start();
	dial_as(osmo_l23_call_dial, "1002");
	hang_up();
	assert(status().state == L23_CALL_ENDED && !connections());
	/* The channel comes, nobody needs it any more; the next call waits for its release. */
	dial_as(osmo_l23_call_dial, "112");
	ms->cellsel.state = GSM322_CONNECTED_MODE_1;
	from_rr(GSM48_RR_EST_CNF, 0);
	assert(rr.data == 1 && rr.l3[1] == GSM48_MT_MM_CM_SERV_ABORT);
	channel_released();
	assert(rr.establish == 2 && (rr.l3[2] & 0x0f) == 2 && status().state == L23_CALL_DIALING);
}

/* A refused caller's RELEASE COMPLETE isn't needed for the next one to ring (EL71 A0E2D260). */
static void test_next_caller(void) {
	active();
	hang_up();
	NETWORK(0x83, GSM48_MT_CC_RELEASE);
	mm->state = GSM48_MM_ST_MM_CONN_ACTIVE;
	ms->settings.cw = 0; /* only the bridge sets it, for a second call */
	NETWORK(0x03, GSM48_MT_CC_SETUP);
	assert(status().state == L23_CALL_INCOMING);
	assert(osmo_l23_call_reject() == 0);
	run();
	assert(sent(GSM48_PDISC_CC, GSM48_MT_CC_RELEASE) && status().state == L23_CALL_NONE);
	NETWORK(0x13, GSM48_MT_CC_SETUP);
	assert(sent(GSM48_PDISC_CC, GSM48_MT_CC_ALERTING) && status().state == L23_CALL_INCOMING);
	NETWORK(0x03, GSM48_MT_CC_RELEASE_COMPL);
	assert(status().state == L23_CALL_INCOMING);
	assert(osmo_l23_call_answer() == 0);
	run();
	assert(sent(GSM48_PDISC_CC, GSM48_MT_CC_CONNECT) && (rr.l3[0] & 0x70) == 0x10);
}

/* The network asks for another bearer: refused, and the call can still be held. */
static void test_modify(void) {
	active();
	NETWORK(0x83, GSM48_MT_CC_MODIFY, 1, 0xa0);
	assert(rr.data == 1 && sent(GSM48_PDISC_CC, GSM48_MT_CC_MODIFY_REJECT));
	/* the speech bearer, then cause 58 */
	assert((rr.l3[3] & 7) == 0 && rr.l3[rr.len - 1] == (0x80 | 58) && rr.l3[rr.len - 3] == 2);
	assert(osmo_l23_call_hold() == 0);
	run();
	assert(sent(GSM48_PDISC_CC, GSM48_MT_CC_HOLD));
}

int main(void) {
	osmo_gettimeofday_override = true;
	osmo_init_logging2(NULL, &log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	test_success();
	test_identity();
	test_layer2_failure();
	test_not_reestablished();
	test_no_cell();
	test_hang_up();
	test_refusals();
	test_requests_meanwhile();
	test_two_calls();
	test_other_connections();
	test_detach();
	test_dial_after_end();
	test_end_unanswered();
	test_end_dialling();
	test_next_caller();
	test_modify();
	return 0;
}
