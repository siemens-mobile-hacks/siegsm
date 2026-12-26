/* SPDX-License-Identifier: MIT */
/* Call control's timers and the end of a call (TS 24.008 5.4): what goes to the network and to
 * the call list. */
#include <assert.h>
#include <string.h>
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/ms.h>
static int record_mm(struct osmocom_ms *ms, struct msgb *msg);
#define gsm48_mmxx_downmsg record_mm
#include "gsm48_cc.c"

void *l23_ctx;
int (*l23_app_start)(void), (*l23_app_work)(void), (*l23_app_exit)(void);
LLIST_HEAD(ms_list);
char *config_dir;
int quit;
struct l23_global_config l23_cfg;

static struct osmocom_ms *phone;
static struct gsm_trans *call;

/* What went to the network, and MM's connection released with it. */
static struct {
	uint8_t type[4], cause[4];
	unsigned messages, releases;
} sent;

/* What the call list was told last. */
static struct {
	int type, cause;
	unsigned count;
} told;

static int record_mm(struct osmocom_ms *ms, struct msgb *msg) {
	struct gsm48_mmxx_hdr *mmh = (void *)msg->data;

	assert(ms == phone && mmh->ref == 5);
	if (mmh->msg_type == GSM48_MMCC_REL_REQ) {
		sent.releases++;
	} else {
		struct gsm48_hdr *gh = (void *)(msg->data + sizeof(*mmh));
		const uint8_t *end = msg->data + msg->len;
		unsigned n = sent.messages++;

		assert(n < 4 && mmh->msg_type == GSM48_MMCC_DATA_REQ);
		sent.type[n] = gh->msg_type;
		/* DISCONNECT has the cause without its tag. */
		const uint8_t *lv = gh->data + (gh->msg_type != GSM48_MT_CC_DISCONNECT);
		if (lv + 2 < end)
			sent.cause[n] = lv[2] & 0x7f;
	}
	msgb_free(msg);
	return 0;
}

static int receive(struct osmocom_ms *ms, int type, void *arg) {
	struct gsm_mncc *data = arg;

	assert(data->callref == 5);
	told.type = type;
	told.cause = data->cause.value;
	told.count++;
	return 0;
}

static void start(int state) {
	struct gsm_trans *trans, *next;

	if (phone) {
		llist_for_each_entry_safe(trans, next, &phone->trans_list, entry)
			trans_free(trans);
		mncc_dequeue(phone);
		talloc_free(phone);
	}
	phone = talloc_zero(NULL, struct osmocom_ms);
	INIT_LLIST_HEAD(&phone->trans_list);
	INIT_LLIST_HEAD(&phone->mmlayer.mm_conn);
	phone->started = true;
	phone->mncc_entity.mncc_recv = receive;
	gsm48_cc_init(phone);
	call = trans_alloc(phone, GSM48_PDISC_CC, 0, 5);
	call->cc.state = state;
	memset(&sent, 0, sizeof(sent));
	memset(&told, 0, sizeof(told));
}

static void network(int type, const uint8_t *ies, size_t len) {
	struct msgb *msg = gsm48_l3_msgb_alloc();
	struct gsm48_hdr *gh = (void *)msgb_put(msg, sizeof(*gh));

	gh->proto_discr = GSM48_PDISC_CC | 0x80;
	gh->msg_type = type;
	memcpy(msgb_put(msg, len), ies, len);
	struct gsm48_mmxx_hdr *mmh = (void *)msgb_push(msg, sizeof(*mmh));
	mmh->msg_type = GSM48_MMCC_DATA_IND;
	mmh->ref = 5;
	gsm48_rcv_cc(phone, msg);
	msgb_free(msg);
	mncc_dequeue(phone);
}

static bool running(int timer) {
	return osmo_timer_pending(&call->cc.timer) && call->cc.Tcurrent == timer;
}

/* T310 guards the time in which the caller hears nothing. */
static void test_t310(void) {
	static const uint8_t own_tones[] = {1, 2, 64};

	start(GSM_CSTATE_INITIATED);
	network(GSM48_MT_CC_CALL_PROC, NULL, 0);
	assert(running(0x310));
	network(GSM48_MT_CC_ALERTING, NULL, 0);
	assert(!osmo_timer_pending(&call->cc.timer));

	for (unsigned i = 0; i < ARRAY_SIZE(own_tones); i++) {
		uint8_t progress[] = {GSM48_IE_PROGR_IND, 2, 0xe0, 0x80 | own_tones[i]};

		start(GSM_CSTATE_INITIATED);
		network(GSM48_MT_CC_CALL_PROC, progress, sizeof(progress));
		assert(call->cc.state == GSM_CSTATE_MO_CALL_PROC && !osmo_timer_pending(&call->cc.timer));
	}
	/* An announcement that starts later. */
	start(GSM_CSTATE_INITIATED);
	network(GSM48_MT_CC_CALL_PROC, NULL, 0);
	assert(running(0x310));
	network(GSM48_MT_CC_PROGRESS, (const uint8_t[]){2, 0xe0, 0x81}, 3);
	assert(!osmo_timer_pending(&call->cc.timer));
}

/* The running timer ends. */
static void expire(int timer) {
	assert(running(timer));
	osmo_timer_del(&call->cc.timer);
	memset(&sent, 0, sizeof(sent));
	memset(&told, 0, sizeof(told));
	gsm48_cc_timeout(call);
	mncc_dequeue(phone);
}

/* RELEASE has just gone out: it is repeated once, then the call is gone. */
static void test_t308(void) {
	assert(sent.messages == 1 && sent.type[0] == GSM48_MT_CC_RELEASE && !sent.releases);
	uint8_t cause = sent.cause[0];

	expire(0x308);
	assert(sent.messages == 1 && sent.type[0] == GSM48_MT_CC_RELEASE && !sent.releases);
	assert(sent.cause[0] == cause && !told.count);
	expire(0x308);
	assert(!sent.messages && sent.releases == 1 && llist_empty(&phone->trans_list));
}

static void test_clearing_timers(void) {
	/* No answer to SETUP. */
	start(GSM_CSTATE_INITIATED);
	gsm48_start_cc_timer(call, 0x303, GSM48_T303_MS);
	expire(0x303);
	assert(sent.messages == 1 && sent.type[0] == GSM48_MT_CC_RELEASE_COMPL && sent.cause[0] == 102);
	assert(sent.releases == 1 && llist_empty(&phone->trans_list));
	assert(told.count == 1 && told.type == MNCC_REL_IND);

	/* Not even a connection to send SETUP on. */
	start(GSM_CSTATE_MM_CONNECTION_PEND);
	gsm48_start_cc_timer(call, 0x303, GSM48_T303_MS);
	expire(0x303);
	assert(!sent.messages && sent.releases == 1 && llist_empty(&phone->trans_list));
	assert(told.count == 1 && told.type == MNCC_REL_IND);

	/* No ringing, then no answer to DISCONNECT and RELEASE. */
	start(GSM_CSTATE_MO_CALL_PROC);
	gsm48_start_cc_timer(call, 0x310, GSM48_T310_MS);
	expire(0x310);
	assert(sent.messages == 1 && sent.type[0] == GSM48_MT_CC_DISCONNECT && sent.cause[0] == 102);
	assert(!sent.releases && told.count == 1 && told.type == MNCC_REL_IND);
	expire(0x305);
	assert(sent.cause[0] == 102);
	test_t308();

	/* The user ends the call. */
	struct gsm_mncc end = {.callref = 5};
	start(GSM_CSTATE_ACTIVE);
	mncc_set_cause(&end, GSM48_CAUSE_LOC_USER, GSM48_CC_CAUSE_NORM_CALL_CLEAR);
	mncc_tx_to_cc(phone, MNCC_DISC_REQ, &end);
	expire(0x305);
	assert(told.count == 1 && told.type == MNCC_REL_IND);
	test_t308();

	/* An answered RELEASE ends the wait. */
	start(GSM_CSTATE_ACTIVE);
	mncc_tx_to_cc(phone, MNCC_REL_REQ, &end);
	assert(running(0x308) && !told.count);
	network(GSM48_MT_CC_RELEASE_COMPL, NULL, 0);
	assert(sent.releases == 1 && llist_empty(&phone->trans_list));
}

/* STATUS: cause, then the network's state of the call. */
static void test_status(void) {
	static const uint8_t active[] = {2, 0xe0, 0x80 | 97, 0xc0 | GSM_CSTATE_ACTIVE};
	static const uint8_t none[] = {2, 0xe0, 0x80 | 97, 0xc0 | GSM_CSTATE_NULL};

	start(GSM_CSTATE_ACTIVE);
	network(GSM48_MT_CC_STATUS, active, sizeof(active));
	network(GSM48_MT_CC_STATUS, none, 3);
	assert(call->cc.state == GSM_CSTATE_ACTIVE && !sent.messages && !told.count);
	network(GSM48_MT_CC_STATUS, none, sizeof(none));
	assert(sent.messages == 1 && sent.type[0] == GSM48_MT_CC_RELEASE_COMPL && sent.cause[0] == 101);
	assert(sent.releases == 1 && llist_empty(&phone->trans_list));
	assert(told.count == 1 && told.type == MNCC_REL_IND);
}

int main(void) {
	l23_ctx = talloc_named_const(NULL, 0, "test_cc");
	msgb_talloc_ctx_init(l23_ctx, 0);
	test_t310();
	test_clearing_timers();
	test_status();
	return 0;
}
