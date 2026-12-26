/* SPDX-License-Identifier: MIT */
/* Drive the phone's CP and RP layers at the MM boundary, with no radio. */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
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
static uint8_t rp_ref; /* of the message in transfer */

/* What layer 3 gave MM, for the tests that look at whole exchanges. */
static struct {
	int type;
	uint32_t ref;
	uint8_t ti, len, l3[200];
} sent[16];
static unsigned sent_n, sent_seen;
static bool recording;
static uint8_t card_ref;
static unsigned card_writes;

int osmo_l23_sms_last_reference(void) { return -1; }
uint8_t osmo_l23_sms_validity(void) { return 0xff; }
void l23_sms_reference_used(uint8_t reference) {
	card_ref = reference;
	card_writes++;
}
static bool card_service;
bool l23_sim_service(unsigned service) { return service == 26 && card_service; }
static int download_result;
static unsigned downloads;
static uint8_t downloaded[200];
static size_t downloaded_n;
int toolkit_download(const uint8_t *sca, size_t sca_len, const uint8_t *tpdu, size_t bytes) {
	assert(sca_len == 2 && !memcmp(sca, "\x91\x21", 2) && bytes <= sizeof(downloaded));
	memcpy(downloaded, tpdu, downloaded_n = bytes);
	downloads++;
	return download_result;
}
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
	assert(submitting && ms == phone && (recording || rc == cause));
	assert(recording || sms->msg_ref == (notifying ? memory_ref : 23));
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
	if (recording) {
		assert(sent_n < sizeof(sent) / sizeof(*sent));
		size_t n = h->msg_type == GSM48_MMSMS_DATA_REQ ? (size_t)(msg->tail - msg->l3h) : 0;
		assert(n <= sizeof(sent->l3));
		sent[sent_n].type = h->msg_type;
		sent[sent_n].ref = h->ref;
		sent[sent_n].ti = h->transaction_id;
		sent[sent_n].len = (uint8_t)n;
		memcpy(sent[sent_n++].l3, msg->l3h, n);
		msgb_free(msg);
		return 0;
	}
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
				assert(msgb_l3len(msg) == 22 && p[1] == 1 && p[2] == 19);
				assert(p[3] == 0 && p[10] == 11);
				rp_ref = p[4];
				/* relative validity, the longest; asks for a report */
				assert(p[11] == 0x31 && p[12] == 23 && p[19] == 0xff && p[20] == 1 && p[21] == 'A');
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
	assert(id == 17 && events++ == 3 && rc == cause);
}

static void submit(uint8_t expected) {
	const struct siegsm_sms_data part = {.reference = 23, .request_report = true,
	        .validity = 0xff, .udl = 1, .data = {'A'}};
	events = 0;
	submitting = true;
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
	feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 4, 5, rp_ref ^ 1, 1, 21}, 7);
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
	if (cause)
		feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 4, 5, rp_ref, 1, cause}, 7);
	else
		feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 2, 3, rp_ref}, 5);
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

/* Past the five seconds that a connection is kept. */
static void wait_kept(void) {
	osmo_gettimeofday_override_add(6, 0);
	osmo_select_main(1);
	osmo_select_main(1);
}

static unsigned results;
static int last_result;
static const struct siegsm_sms_data *next_part;

static void result(uint32_t id, int rc) {
	assert(id == 17);
	results++;
	last_result = rc;
	if (!rc && next_part) {
		const struct siegsm_sms_data *part = next_part;
		next_part = NULL;
		assert(!osmo_l23_sms_send(17, "+1001", part));
	}
}

/* The next thing that went to MM, of this type. */
static const uint8_t *next_sent(int type) {
	assert(sent_seen < sent_n && sent[sent_seen].type == type);
	ref = sent[sent_seen].ref;
	ti = sent[sent_seen].ti;
	return sent[sent_seen++].l3;
}

static void nothing_sent(void) {
	assert(sent_seen == sent_n);
	sent_n = sent_seen = 0;
}

/* One attempt up to the acknowledged CP-DATA. Its TPDU from TP-MTI on. */
static const uint8_t *attempt(void) {
	osmo_select_main(1);
	next_sent(GSM48_MMSMS_EST_REQ);
	feed(GSM48_MMSMS_EST_CNF, NULL, 0);
	const uint8_t *p = next_sent(GSM48_MMSMS_DATA_REQ);
	assert(p[0] == ((ti << 4) | 9) && p[1] == 1 && p[3] == 0);
	assert(p[4] != rp_ref);
	rp_ref = p[4];
	feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){0x89 | ti << 4, 4}, 2);
	return p + 11;
}

static void answer(uint8_t rp_cause) {
	uint8_t pd = 0x89 | ti << 4;
	if (rp_cause)
		feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 4, 5, rp_ref, 1, rp_cause}, 7);
	else
		feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 2, 3, rp_ref}, 5);
}

static void closed(void) {
	const uint8_t *p = next_sent(GSM48_MMSMS_DATA_REQ);
	assert(p[0] == ((ti << 4) | 9) && p[1] == 4);
	next_sent(GSM48_MMSMS_REL_REQ);
}

static void begin(const struct siegsm_sms_data *part) {
	nothing_sent();
	results = 0;
	card_writes = 0;
	assert(!osmo_l23_sms_send(17, "+1001", part));
}

/* EL71 A0E2EC2E, A0E2ED96: up to two more, at once, the same TP-MR, marked as a repeat. */
static void repeats(void) {
	static const struct siegsm_sms_data part = {.reference = 9, .validity = 0xa7, .udl = 1, .data = {'A'}};

	recording = submitting = true;
	osmo_l23_sms_callbacks(store, result, allowed);
	begin(&part);
	for (unsigned i = 0; i < 3; i++) {
		const uint8_t *tpdu = attempt();
		assert(tpdu[0] == (i ? 0x15 : 0x11) && tpdu[1] == 9 && tpdu[8] == 0xa7);
		assert(!results && card_writes == 1 && card_ref == 9);
		if (i == 1) {
			feed(GSM48_MMSMS_ERR_IND, NULL, 0); /* the connection was lost */
		} else {
			answer(GSM411_RP_CAUSE_MO_TEMP_FAIL);
			closed();
		}
	}
	osmo_select_main(1);
	assert(results == 1 && last_result == GSM411_RP_CAUSE_MO_TEMP_FAIL);
	nothing_sent();

	/* The causes that end it at once. */
	static const uint8_t final[] = {1, 8, 10, 21, 28, 30, 95, 96, 97, 99};
	for (unsigned i = 0; i < sizeof(final); i++) {
		begin(&part);
		attempt();
		answer(final[i]);
		closed();
		osmo_select_main(1);
		assert(results == 1 && last_result == final[i]);
	}

	/* The centre has it from the first attempt: C5 counts then, not on the first. */
	begin(&part);
	for (unsigned i = 0; i < 2; i++) {
		attempt();
		uint8_t pd = 0x89 | ti << 4;
		feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){pd, 1, 8, 5, rp_ref, 1, 41, 0x41, 2, 1, 0xc5}, 11);
		closed();
		assert(results == i);
	}
	assert(!last_result);

	/* Answers cut short fail, and are not read past their end. */
	static const uint8_t whole[] = {1, 41, 0x41, 2, 1, 0xc5};
	for (unsigned n = 0; n < sizeof(whole); n++) {
		begin(&part);
		for (unsigned i = 0; i < 3 && !results; i++) {
			attempt();
			uint8_t *error = malloc(5 + n);
			memcpy(error, (uint8_t[]){0x89 | ti << 4, 1, 2 + n, 5, rp_ref}, 5);
			memcpy(error + 5, whole, n);
			feed(GSM48_MMSMS_DATA_IND, error, 5 + n);
			free(error);
			while (sent_seen < sent_n && sent[sent_seen].type != GSM48_MMSMS_EST_REQ)
				sent_seen++;
		}
		assert(results == 1 && last_result > 0);
		sent_n = sent_seen = 0;
		assert(llist_empty(&phone->trans_list));
	}
}

/* The connection kept for the part before went, without a word on it. */
static void old_gone(uint32_t old_ref) {
	assert(sent_seen < sent_n && sent[sent_seen].type == GSM48_MMSMS_REL_REQ);
	assert(sent[sent_seen++].ref == old_ref && old_ref != ref);
	nothing_sent();
}

/* TS 24.011 5.4: the connection of a part ends with the CP-DATA of the next. */
static void long_message(void) {
	static const struct siegsm_sms_data parts[3] = {
		{.udhi = 1, .reference = 1, .validity = 255, .udl = 9, .data = {6, 8, 4, 0, 1, 3, 1, 'A'}},
		{.udhi = 1, .reference = 2, .validity = 255, .udl = 9, .data = {6, 8, 4, 0, 1, 3, 2, 'B'}},
		{.udhi = 1, .reference = 3, .validity = 255, .udl = 9, .data = {6, 8, 4, 0, 1, 3, 3, 'C'}},
	};

	/* Kept after the first, after the second's failure and its repeat; closed after the third. */
	begin(&parts[0]);
	assert(attempt()[1] == 1);
	next_part = &parts[1];
	answer(0);
	nothing_sent(); /* neither CP-ACK nor release */
	assert(results == 1);
	uint32_t old = ref;
	uint8_t old_ti = ti;
	assert(attempt()[1] == 2 && ti == (old_ti + 1) % 7);
	old_gone(old);
	old = ref;
	answer(GSM411_RP_CAUSE_MO_TEMP_FAIL);
	nothing_sent();
	const uint8_t *tpdu = attempt();
	assert(tpdu[0] == 0x55 && tpdu[1] == 2 && results == 1);
	old_gone(old);
	old = ref;
	next_part = &parts[2];
	answer(0);
	assert(attempt()[1] == 3);
	old_gone(old);
	answer(0);
	closed();
	assert(results == 3 && !last_result);
	nothing_sent();

	/* The next part doesn't come: the CP-ACK, late, and the release. The network's repeated
	 * CP-DATA meanwhile gets no answer of its own. */
	begin(&parts[0]);
	attempt();
	answer(0);
	old = ref;
	answer(0);
	nothing_sent();
	wait_kept();
	closed();
	assert(ref == old);
	nothing_sent();

	/* The new connection is refused: the old one ends as ever, and the part is sent again. */
	begin(&parts[0]);
	attempt();
	next_part = &parts[1];
	answer(0);
	old = ref;
	osmo_select_main(1);
	next_sent(GSM48_MMSMS_EST_REQ);
	feed(GSM48_MMSMS_REL_IND, NULL, 0);
	closed();
	assert(ref == old);
	nothing_sent();
	assert(attempt()[0] == 0x55);
	nothing_sent();
	answer(GSM411_RP_CAUSE_MO_SMS_REJECTED); /* final: the third is never given */
	assert(results == 2 && last_result == GSM411_RP_CAUSE_MO_SMS_REJECTED);
	wait_kept();
	closed();
	nothing_sent();

	/* The link is lost while it is kept: nothing is left to release. */
	begin(&parts[0]);
	attempt();
	answer(0);
	feed(GSM48_MMSMS_ERR_IND, NULL, 0);
	wait_kept();
	nothing_sent();
	assert(llist_empty(&phone->trans_list));
}

static unsigned stored;
static int store_any(const uint8_t *sca, size_t sca_len, const uint8_t *tpdu, size_t len) {
	(void)sca; (void)sca_len; (void)tpdu; (void)len;
	stored++;
	return 0;
}

/* A message with this PID and DCS; its RP-MR is n. */
static void incoming(uint8_t n, uint8_t pid, uint8_t dcs) {
	uint8_t msg[sizeof(deliver)];
	memcpy(msg, deliver, sizeof(msg));
	msg[4] = n;
	msg[15] = pid;
	msg[16] = dcs;
	assert(msg[10] == 4 && msg[11] == 4);
	ref = 100u + n;
	ti = 8;
	stored = downloads = 0;
	feed(GSM48_MMSMS_EST_IND, msg, sizeof(msg));
	assert(next_sent(GSM48_MMSMS_DATA_REQ)[1] == 4); /* CP-ACK */
}

/* What the network gets, then the end of the connection. */
static void relayed(const char *rp, uint8_t n) {
	assert(sent[sent_seen].len == 3 + n);
	const uint8_t *p = next_sent(GSM48_MMSMS_DATA_REQ);
	assert(p[1] == 1 && p[2] == n && !memcmp(p + 3, rp, n));
	feed(GSM48_MMSMS_DATA_IND, (uint8_t[]){0x09, 4}, 2);
	next_sent(GSM48_MMSMS_REL_REQ);
	nothing_sent();
	assert(llist_empty(&phone->trans_list));
}

/* EL71 A0D9F1A4, A09BBFB4: the answer to the network is the card's. */
static void for_the_card(void) {
	recording = true;
	submitting = false;
	osmo_l23_sms_callbacks(store_any, result, allowed);
	nothing_sent();
	/* The service, both PIDs and class 2, or an ordinary message. */
	static const struct { bool service; uint8_t pid, dcs; bool card; } sorts[] = {
	        {true, 0x7f, 0xf6, true}, {true, 0x7c, 0x12, true}, {true, 0x7f, 0x56, true},
	        {false, 0x7f, 0xf6, false}, {true, 0x7f, 0xf5, false}, {true, 0x7f, 0x02, false},
	        {true, 0x7f, 0xe2, false}, {true, 0x7e, 0xf6, false}, {true, 0, 0xf6, false}};
	for (unsigned i = 0; i < sizeof(sorts) / sizeof(*sorts); i++) {
		card_service = sorts[i].service;
		incoming((uint8_t)i, sorts[i].pid, sorts[i].dcs);
		assert(downloads == sorts[i].card && stored == !sorts[i].card);
		if (sorts[i].card) {
			nothing_sent();
			assert(downloaded_n == 16 && downloaded[0] == 4 && downloaded[5] == sorts[i].pid);
			osmo_l23_sms_downloaded(i ? 0x91 : 0x90, NULL, 0);
			osmo_select_main(1);
		}
		relayed((char[]){2, (char)i}, 2);
	}
	card_service = true;
	static const struct { uint8_t sw1, dcs; const char *data; uint8_t n; const char *rp; uint8_t rp_n; } answers[] = {
	        {0x9f, 0xf6, "\1\2\3", 3, "\2\7\x41\x08\0\7\x7f\xf6\3\1\2\3", 12},
	        {0x9f, 0xf2, "\x41\xe1\x90\x58\x34\x1e\1", 7,
	         "\2\7\x41\x0c\0\7\x7f\xf2\x08\x41\xe1\x90\x58\x34\x1e\1", 16},
	        {0x9e, 0xf6, "\1", 1, "\4\7\1\x6f\x41\7\0\xd5\7\x7f\xf6\1\1", 13},
	        {0x9e, 0xf6, "", 0, "\4\7\1\x6f\x41\3\0\xd5\0", 9},
	        {0x93, 0xf6, "", 0, "\4\7\1\x6f\x41\3\0\xd4\0", 9},
	        {0x6f, 0xf6, "", 0, "\4\7\1\x5f", 4}, {0x98, 0xf6, "x", 1, "\4\7\1\x5f", 4}};
	for (unsigned i = 0; i < sizeof(answers) / sizeof(*answers); i++) {
		incoming(7, 0x7f, answers[i].dcs);
		osmo_l23_sms_downloaded(answers[i].sw1, (const uint8_t *)answers[i].data, answers[i].n);
		osmo_select_main(1);
		relayed(answers[i].rp, answers[i].rp_n);
	}
	/* 160 octets at most. */
	static uint8_t lots[250];
	incoming(7, 0x7f, 0xf6);
	osmo_l23_sms_downloaded(0x9f, lots, sizeof(lots));
	osmo_select_main(1);
	assert(sent[sent_seen].len == 3 + 4 + 5 + 160 && sent[sent_seen].l3[6] == 165 && sent[sent_seen].l3[11] == 160);
	relayed((const char *)sent[sent_seen].l3 + 3, 4 + 5 + 160);

	/* Not taken: no application, the card busy, too long for it. */
	download_result = -ENOTSUP;
	incoming(8, 0x7f, 0xf6);
	assert(stored == 1);
	relayed("\2\x08", 2);
	static const struct { int rc; uint8_t cause; } refused[] = {{-EBUSY, 111}, {-EINVAL, 95}, {-ENOMEM, 22}};
	for (unsigned i = 0; i < 3; i++) {
		download_result = refused[i].rc;
		incoming(9, 0x7f, 0xf6);
		assert(!stored);
		relayed((char[]){4, 9, 1, (char)refused[i].cause}, 4);
	}
	download_result = 0;

	/* The network left before the card answered; the next message isn't answered with it. */
	incoming(10, 0x7f, 0xf6);
	feed(GSM48_MMSMS_REL_IND, NULL, 0);
	assert(llist_empty(&phone->trans_list));
	osmo_l23_sms_downloaded(0x90, NULL, 0);
	osmo_select_main(1);
	sent_n = sent_seen = 0;
	incoming(11, 0x7f, 0xf6);
	osmo_select_main(1);
	nothing_sent();
	osmo_l23_sms_downloaded(0x90, NULL, 0);
	osmo_select_main(1);
	relayed("\2\x0b", 2);
	/* TPDUs cut anywhere are the store's, not the card's. */
	for (uint8_t n = 1; n < 15; n++) {
		uint8_t *msg = malloc(10u + n);
		memcpy(msg, deliver, 10u + n);
		msg[2] = 7 + n;
		msg[4] = n;
		msg[9] = n;
		if (n > 5)
			msg[15] = 0x7f;
		if (n > 6)
			msg[16] = 0xf6;
		ref = 200u + n;
		stored = downloads = 0;
		feed(GSM48_MMSMS_EST_IND, msg, 10u + n);
		free(msg);
		assert(!downloads && stored == 1);
		next_sent(GSM48_MMSMS_DATA_REQ);
		relayed((char[]){2, (char)n}, 2);
	}
	recording = false;
}

int main(void) {
	struct log_info log = {0};
	osmo_init_logging2(NULL, &log);
	osmo_gettimeofday_override = true;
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
	/* Only a full mailbox makes the network hold messages back. */
	const int others[] = {-ENOTSUP, -EINVAL, -EILSEQ, -EIO, -ENOMEM, -ESTALE};
	for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++)
		receive(others[i], GSM411_RP_CAUSE_PROTOCOL_ERR);
	submit(GSM411_RP_CAUSE_MO_SMS_REJECTED);
	submit(0);
	memory(0);
	memory(GSM411_RP_CAUSE_MO_TEMP_FAIL);
	submit(0);
	repeats();
	long_message();
	for_the_card();
	return 0;
}
