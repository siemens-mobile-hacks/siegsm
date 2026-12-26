/* SPDX-License-Identifier: MIT */
/* Drive the phone's CP and RP layers at the MM boundary, with no radio. */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/select.h>
#include <osmocom/core/talloc.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm411_sms.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/bb/mobile/mncc.h>
#include <osmocom/bb/mobile/transaction.h>
#include <osmocom/gsm/protocol/gsm_04_11.h>
#include <siegsm/sms.h>
#include <siegsm/l23/osmo_l23_sms.h>

/* Fixed dialling's answer. */
static int fdn;
int osmo_l23_fdn_check(const char *number) { (void)number; return fdn; }

LLIST_HEAD(ms_list);
void *l23_ctx;
static struct osmocom_ms *phone;
static unsigned events;
static int store_result;
static uint8_t cause;
static uint32_t ref = 42;
static uint8_t ti = 8;
static bool submitting, notifying;
static unsigned unrelated;
static uint8_t memory_ref;
static int interrupted;
static const uint8_t deliver[] = {
	0x09, 1, 23, 1, 0xfe, 2, 0x91, 0x21, 0, 16,
	4, 4, 0x91, 0x01, 0x10, 0, 0, 0x62, 0x21, 0x61, 0, 0, 0, 0, 1, 'A'
};

void _gsm48_cc_trans_free(struct gsm_trans *trans) { assert(0); }
void _gsm480_ss_trans_free(struct gsm_trans *trans) { assert(0); }
void _gsm44068_gcc_bcc_trans_free(struct gsm_trans *trans) { assert(0); }
void l23_vty_ms_notify(struct osmocom_ms *ms, const char *fmt, ...) {}
struct gsm_trans *trans_find_ongoing_gcc_bcc(struct osmocom_ms *ms) { return NULL; }
const char *get_mmxx_name(int value) { return "test"; }

void mobile_prim_ntfy_sms_new(struct osmocom_ms *ms, struct gsm_sms *sms) { assert(0); }
void mobile_prim_ntfy_sms_status(struct osmocom_ms *ms, struct gsm_sms *sms, uint8_t rc) {
	assert(submitting && ms == phone && rc == cause);
	assert(sms->msg_ref == (notifying ? memory_ref : 23));
}

struct msgb *gsm48_mmxx_msgb_alloc(int type, uint32_t ref, uint8_t ti, uint8_t sapi) {
	struct msgb *msg = msgb_alloc(512, "test");
	struct gsm48_mmxx_hdr *h = (void *)msgb_put(msg, sizeof(*h));
	*h = (struct gsm48_mmxx_hdr){.msg_type = type, .ref = ref, .transaction_id = ti, .sapi = sapi};
	return msg;
}

static int store(const uint8_t *sca, size_t sca_len, const uint8_t *tpdu, size_t len) {
	assert(events++ == 1);
	assert(sca_len == 2 && !memcmp(sca, deliver + 6, sca_len));
	assert(len == 16 && !memcmp(tpdu, deliver + 10, len));
	return store_result;
}

int gsm48_mmxx_downmsg(struct osmocom_ms *ms, struct msgb *msg) {
	const struct gsm48_mmxx_hdr *h = (void *)msg->data;
	assert(ms == phone && h->sapi == 3);
	if (submitting && h->msg_type == GSM48_MMSMS_EST_REQ) {
		assert(events++ == 0);
		ti = h->transaction_id;
		ref = h->ref;
	} else if (submitting) {
		assert(h->ref == ref && h->transaction_id == ti);
		if (h->msg_type == GSM48_MMSMS_REL_REQ) {
			assert(events++ == (notifying ? 3 : 4));
		} else {
			assert(h->msg_type == GSM48_MMSMS_DATA_REQ);
			const uint8_t *p = msg->l3h;
			assert(p[0] == ((ti << 4) | 9));
			if (unrelated) {
				assert(events == 2);
				if (unrelated == 1) {
					const uint8_t error[] = {1, 4, 4, 22, 1, 0x51};
					assert(msgb_l3len(msg) == 7 && !memcmp(p + 1, error, sizeof(error)));
				} else {
					assert(msgb_l3len(msg) == 2 && p[1] == 4);
				}
				unrelated--;
				msgb_free(msg);
				return 0;
			}
			if (events == 1 && notifying) {
				/* CP-DATA with the two octets of RP-SMMA */
				assert(msgb_l3len(msg) == 5 && p[1] == 1 && p[2] == 2 && p[3] == 6);
				memory_ref = p[4];
			} else if (events == 1) {
				assert(msgb_l3len(msg) == 21 && p[1] == 1 && p[2] == 18);
				assert(p[3] == 0 && p[4] == 23 && p[10] == 10);
				assert(p[11] == 0x21 && p[12] == 23 && p[19] == 1 && p[20] == 'A');
			} else {
				assert(events == 2 && msgb_l3len(msg) == 2 && p[1] == 4);
			}
			events++;
		}
	} else if (h->msg_type == GSM48_MMSMS_REL_REQ) {
		assert(h->ref == ref && h->transaction_id == ti && events++ == 3);
	} else {
		assert(h->ref == ref && h->transaction_id == ti && h->msg_type == GSM48_MMSMS_DATA_REQ);
		const uint8_t cp_ack[] = {0x89, 4};
		const uint8_t rp_ack[] = {0x89, 1, 2, 2, 0xfe};
		const uint8_t rp_error[] = {0x89, 1, 4, 4, 0xfe, 1, cause};
		assert(events == 0 || events == 2);
		const uint8_t *p = !events ? cp_ack : cause ? rp_error : rp_ack;
		size_t n = !events ? sizeof(cp_ack) : cause ? sizeof(rp_error) : sizeof(rp_ack);
		assert(msgb_l3len(msg) == n && !memcmp(msg->l3h, p, n));
		events++;
	}
	msgb_free(msg);
	return 0;
}

static void feed(int type, const uint8_t *data, size_t bytes) {
	struct msgb *msg = gsm48_mmxx_msgb_alloc(type, ref, ti, 3);
	if (bytes) {
		msg->l3h = msgb_put(msg, bytes);
		memcpy(msg->l3h, data, bytes);
	}
	assert(!gsm411_rcv_sms(phone, msg));
	msgb_free(msg);
}

static void receive(int rc, uint8_t expected) {
	events = 0;
	store_result = rc;
	cause = expected;
	feed(GSM48_MMSMS_EST_IND, deliver, sizeof(deliver));
	assert(events == 3 && !llist_empty(&phone->trans_list));
	feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){0x09, 4}, 2);
	assert(events == 4 && llist_empty(&phone->trans_list));
}

static bool allowed(void) { return true; }

static void done(uint32_t id, int rc) {
	assert(id == 17 && events++ == (interrupted ? 2 : 3) && rc == cause);
}

static void submit(uint8_t expected, int failure) {
	const struct siegsm_sms_data part = {.reference = 23, .request_report = true, .udl = 1, .data = {'A'}};
	events = 0;
	submitting = true;
	interrupted = failure;
	cause = expected;
	assert(!osmo_l23_sms_send(17, "+1001", &part));
	osmo_select_main(1);
	assert(events == 1 && ti < 7);
	feed(GSM48_MMSMS_EST_CNF, NULL, 0);
	assert(events == 2);
	uint8_t pd = 0x89 | (ti << 4);
	feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 4}, 2);
	assert(events == 2);
	struct gsm_trans *trans = llist_first_entry(&phone->trans_list, struct gsm_trans, entry);
	struct gsm411_smr_inst *relay = &trans->sms.smr_inst;
	assert(relay->rp_state == GSM411_RPS_WAIT_FOR_RP_ACK && osmo_timer_pending(&relay->rp_timer));
	struct timeval expiry = relay->rp_timer.timeout;
	/* CP acknowledges all three unrelated messages. DATA and ACK
	 * elicit an RP error. None can complete reference 23. */
	unrelated = 3;
	feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 4, 5, 22, 1, 21}, 7);
	assert(events == 2 && unrelated == 2);
	feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 2, 3, 22}, 5);
	assert(events == 2 && unrelated == 0);
	feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 4}, 2);
	assert(events == 2 && !llist_empty(&phone->trans_list));
	uint8_t data[sizeof(deliver)];
	memcpy(data, deliver, sizeof(data));
	data[0] = pd;
	data[4] = 22;
	unrelated = 2;
	feed(GSM48_MMSMS_DATA_IND, data, sizeof(data));
	assert(events == 2 && unrelated == 0);
	feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 4}, 2);
	assert(events == 2 && !llist_empty(&phone->trans_list));
	assert(relay->rp_state == GSM411_RPS_WAIT_FOR_RP_ACK && osmo_timer_pending(&relay->rp_timer));
	assert(expiry.tv_sec == relay->rp_timer.timeout.tv_sec &&
	        expiry.tv_usec == relay->rp_timer.timeout.tv_usec);
	if (failure) {
		feed(failure, NULL, 0);
		assert(events == 3 && llist_empty(&phone->trans_list));
		return;
	}
	if (cause)
		feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 4, 5, 23, 1, cause}, 7);
	else
		feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 2, 3, 23}, 5);
	assert(events == 5 && llist_empty(&phone->trans_list));
}

/* The same relay procedure as a message, without a message. */
static void memory(uint8_t error) {
	events = 0;
	submitting = notifying = true;
	cause = error;
	assert(!osmo_l23_sms_memory_available());
	osmo_select_main(1);
	assert(events == 1);
	feed(GSM48_MMSMS_EST_CNF, NULL, 0);
	assert(events == 2);
	uint8_t pd = 0x89 | (ti << 4);
	feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 4}, 2);
	if (error)
		feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 4, 5, memory_ref, 1, error}, 7);
	else
		feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 2, 3, memory_ref}, 5);
	assert(events == 4 && llist_empty(&phone->trans_list));
	notifying = false;
}

int main(void) {
	struct log_info log = {0};
	osmo_init_logging2(NULL, &log);
	osmo_select_init();
	phone = talloc_zero(NULL, struct osmocom_ms);
	phone->started = true;
	phone->name = "test";
	INIT_LLIST_HEAD(&phone->trans_list);
	llist_add(&phone->entity, &ms_list);
	osmo_l23_sms_callbacks(store, done, allowed);
	osmo_l23_sms_init();
	strcpy(phone->subscr.sms_sca, "+1234");
	receive(0, 0);
	receive(-ENOSPC, GSM411_RP_CAUSE_MT_MEM_EXCEEDED);
	receive(-ENOTSUP, GSM411_RP_CAUSE_SEMANT_INC_MSG);
	submit(GSM411_RP_CAUSE_MO_SMS_REJECTED, GSM48_MMSMS_ERR_IND);
	submit(GSM411_RP_CAUSE_MO_SMS_REJECTED, GSM48_MMSMS_REL_IND);
	submit(GSM411_RP_CAUSE_MO_TEMP_FAIL, 0);
	submit(0, 0);
	memory(0);
	memory(GSM411_RP_CAUSE_MO_TEMP_FAIL);
	submit(0, 0);
	return 0;
}
