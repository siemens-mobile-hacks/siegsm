/* SPDX-License-Identifier: MIT */
/* Exercise the real SS encoder, decoder, transaction list and event loop.
 * Replace only the MM transport, with traffic shaped like the web relay. */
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
#include <osmocom/bb/mobile/gsm480_ss.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/bb/mobile/mncc.h>
#include <osmocom/bb/mobile/transaction.h>
#include <siegsm/ussd.h>
#include <siegsm/l23/osmo_l23_ussd.h>

/* Fixed dialling's answer. */
static int fdn;
int osmo_l23_fdn_check(const char *number) { (void)number; return fdn; }

LLIST_HEAD(ms_list);
static struct osmocom_ms *phone;
static uint32_t ref, before, last_id;
static unsigned messages, connections_released;
static unsigned results;
static int status;
static bool more;
static char text[L23_USSD_TEXT];
static uint8_t sent[256];
static size_t sent_len;

void _gsm48_cc_trans_free(struct gsm_trans *trans) { assert(0); }
void _gsm411_sms_trans_free(struct gsm_trans *trans) { assert(0); }
void _gsm44068_gcc_bcc_trans_free(struct gsm_trans *trans) { assert(0); }
void l23_vty_ms_notify(struct osmocom_ms *ms, const char *fmt, ...) {}
struct gsm_trans *trans_find_ongoing_gcc_bcc(struct osmocom_ms *ms) { return NULL; }
const char *get_mmxx_name(int value) { return "test"; }

struct msgb *gsm48_mmxx_msgb_alloc(int type, uint32_t callref, uint8_t ti, uint8_t sapi) {
	struct msgb *msg = msgb_alloc(512, "test");
	struct gsm48_mmxx_hdr *h = (void *)msgb_put(msg, sizeof(*h));
	*h = (struct gsm48_mmxx_hdr){.msg_type = type, .ref = callref, .transaction_id = ti};
	return msg;
}

int gsm48_mmxx_downmsg(struct osmocom_ms *ms, struct msgb *msg) {
	struct gsm48_mmxx_hdr *h = (void *)msg->data;
	assert(ms == phone);
	if (h->msg_type == GSM48_MMSS_EST_REQ) {
		before = ref;
		ref = h->ref;
	} else {
		assert(h->ref == ref || h->ref == 900 || h->ref == before);
	}
	connections_released += h->msg_type == GSM48_MMSS_REL_REQ;
	if (h->msg_type == GSM48_MMSS_DATA_REQ) {
		messages++;
		sent_len = msgb_l3len(msg);
		assert(sent_len <= sizeof(sent));
		memcpy(sent, msgb_l3(msg), sent_len);
	}
	msgb_free(msg);
	return 0;
}

static int feed_any(uint32_t callref, int type, const uint8_t *data, size_t bytes) {
	struct msgb *msg = gsm48_mmxx_msgb_alloc(type, callref, 8, 0);
	if (bytes) {
		msg->l3h = msgb_put(msg, bytes);
		memcpy(msg->l3h, data, bytes);
	}
	int rc = gsm480_rcv_ss(phone, msg);
	msgb_free(msg);
	return rc;
}

static void feed_to(uint32_t callref, int type, const uint8_t *data, size_t bytes) {
	assert(feed_any(callref, type, data, bytes) == 0);
}

static void feed(int type, const uint8_t *data, size_t bytes) {
	feed_to(ref, type, data, bytes);
}

static void result(uint32_t id, int rc, const char *s, bool prompt) {
	assert((id == 42 || (id & L23_USSD_NETWORK)) && strlen(s) < sizeof(text));
	last_id = id;
	strcpy(text, s);
	status = rc;
	more = prompt;
	results++;
}

static void start(void) {
	static const uint8_t request[] = {
		0x0b,0x3b,0x1c,20,0xa1,18,2,1,5,2,1,0x3b,0x30,10,
		4,1,0x0f,4,5,0xaa,0x18,0x0c,0x36,2
	};
	results = 0;
	sent_len = 0;
	assert(osmo_l23_ussd_send(42, "*100#") == 0);
	assert(osmo_l23_ussd_send(43, "*101#") == -EBUSY);
	assert(osmo_l23_ussd_cancel(43) == -ENOENT);
	assert(osmo_l23_ussd_reply(42, "1") == -EBUSY);
	osmo_select_main(1);
	assert(!results && !llist_empty(&phone->trans_list));
	feed(GSM48_MMSS_EST_CNF, NULL, 0);
	assert(sent_len == sizeof(request) && !memcmp(sent, request, sent_len));
}

#define EXPECT(...) do { const uint8_t want[] = {__VA_ARGS__}; \
	assert(sent_len == sizeof(want) && !memcmp(sent, want, sent_len)); } while (0)

/* The network's message on a connection of its own (TI 0 of the other side). */
static void network(uint8_t type, const uint8_t *facility, size_t n) {
	uint8_t msg[200] = {0x0b, type};
	size_t at = 2;
	if (type == 0x3b && facility)
		msg[at++] = 0x1c;
	if (facility) {
		msg[at++] = (uint8_t)n;
		memcpy(msg + at, facility, n);
	}
	sent_len = 0;
	feed_to(ref, type == 0x3b ? GSM48_MMSS_EST_IND : GSM48_MMSS_DATA_IND, msg,
	        facility ? at + n : 2);
}
#define NETWORK(type, ...) \
	network(type, (const uint8_t[]){__VA_ARGS__}, sizeof((const uint8_t[]){__VA_ARGS__}))
#define REQUEST(id, letter) 0xa1,14,2,1,id,2,1,0x3c,0x30,6,4,1,15,4,1,letter
#define NOTIFY(id, letter) 0xa1,14,2,1,id,2,1,0x3d,0x30,6,4,1,15,4,1,letter

static bool open_session(void) { return !llist_empty(&phone->trans_list); }

static void after(int seconds) {
	osmo_gettimeofday_override_add(seconds, 0);
	osmo_timers_update();
}

static void begin(void) {
	assert(!open_session());
	ref++;
	results = messages = connections_released = 0;
}

static void from_the_network(void) {
	/* A notification is confirmed at once and shown. It may be followed by a request. */
	begin();
	NETWORK(0x3b, NOTIFY(3, 'A'));
	EXPECT(0x8b, 0x3a, 5, 0xa2, 3, 2, 1, 3);
	assert(results == 1 && (last_id & L23_USSD_NETWORK) && !status && !more && !strcmp(text, "A"));
	uint32_t first = last_id;
	after(59);
	assert(open_session() && results == 1);
	NETWORK(0x3a, REQUEST(4, 'B'));
	assert(!sent_len && results == 2 && last_id != first && more && !strcmp(text, "B"));
	after(3600); /* the user may take their time */
	assert(open_session() && results == 2);
	assert(osmo_l23_ussd_reply(first, "x") == -ENOENT);
	assert(osmo_l23_ussd_reply(last_id, "") == -EINVAL);
	assert(osmo_l23_ussd_reply(last_id, "Ж") == -EILSEQ);
	assert(osmo_l23_ussd_reply(last_id, "Hi {") == 0);
	osmo_select_main(1);
	/* H i space ESC ( in septets */
	EXPECT(0x8b, 0x3a, 22, 0xa2, 20, 2, 1, 4, 0x30, 15, 2, 1, 0x3c, 0x30, 10, 4, 1, 15, 4, 5,
	       0xc8, 0x34, 0x68, 0x83, 0x02);
	assert(results == 2);
	feed(GSM48_MMSS_DATA_IND, (const uint8_t[]){0x0b, 0x2a}, 2);
	assert(results == 3 && !status && !more && !text[0] && !open_session());

	/* 60 s after an answer the phone ends the session; the user of a request hears of it. */
	begin();
	NETWORK(0x3b, NOTIFY(3, 'A'));
	after(61);
	EXPECT(0x8b, 0x2a);
	assert(results == 1 && !open_session() && connections_released == 1);
	begin();
	NETWORK(0x3b, REQUEST(3, 'A'));
	assert(osmo_l23_ussd_reply(last_id, "1") == 0);
	osmo_select_main(1);
	after(61);
	assert(results == 2 && status == -ETIMEDOUT && !open_session());

	/* The user gives up: RELEASE COMPLETE without a component. */
	begin();
	NETWORK(0x3b, REQUEST(3, 'A'));
	assert(osmo_l23_ussd_cancel(last_id) == 0);
	osmo_select_main(1);
	EXPECT(0x8b, 0x2a);
	assert(results == 2 && status == -ECANCELED && !open_session());

	/* The network ends it, or sends more, before the user has answered. */
	begin();
	NETWORK(0x3b, REQUEST(3, 'A'));
	feed(GSM48_MMSS_DATA_IND, (const uint8_t[]){0x0b, 0x2a}, 2);
	assert(results == 2 && status == -ECONNABORTED && !more && !open_session());
	begin();
	NETWORK(0x3b, REQUEST(3, 'A'));
	NETWORK(0x3a, REQUEST(4, 'B'));
	EXPECT(0x8b, 0x2a, 8, 2, 0xe0, 0x80 | 98);
	assert(results == 2 && status == -ECONNABORTED && !open_session());

	/* A session at a time. Our own next code ends one that the network left open. */
	begin();
	NETWORK(0x3b, REQUEST(3, 'A'));
	uint32_t mine = ref;
	ref = 900;
	NETWORK(0x3b, NOTIFY(9, 'C'));
	EXPECT(0x8b, 0x2a, 0x1c, 8, 0xa3, 6, 2, 1, 9, 2, 1, 72);
	assert(results == 1 && open_session());
	ref = mine;
	assert(osmo_l23_ussd_send(42, "*100#") == -EBUSY);
	feed(GSM48_MMSS_REL_IND, NULL, 0);
	begin();
	NETWORK(0x3b, NOTIFY(3, 'A'));
	assert(osmo_l23_ussd_send(42, "*100#") == 0);
	/* Our own is about to begin. */
	uint32_t old = ref;
	ref = 900;
	NETWORK(0x3b, NOTIFY(9, 'C'));
	EXPECT(0x8b, 0x2a, 0x1c, 8, 0xa3, 6, 2, 1, 9, 2, 1, 72);
	ref = old;
	osmo_select_main(1);
	assert(connections_released == 2 && results == 1);
	assert(osmo_l23_ussd_cancel(42) == 0);
	osmo_select_main(1);
	assert(results == 2 && !open_session());

	/* An alphabet that can't be shown: error 71, and the session goes on. */
	begin();
	NETWORK(0x3b, 0xa1,15,2,1,3,2,1,0x3c,0x30,7,4,1,0x44,4,2,1,2);
	EXPECT(0x8b, 0x3a, 8, 0xa3, 6, 2, 1, 3, 2, 1, 71);
	assert(!results && open_session());
	NETWORK(0x3a, NOTIFY(4, 'D'));
	assert(results == 1 && !strcmp(text, "D"));
	after(61);
	assert(!open_session());
}

static void broken(void) {
#define REJECTED(...) do { \
	EXPECT(0x8b, 0x2a, 0x1c, __VA_ARGS__); \
	assert(!results && !open_session() && connections_released == 1); } while (0)
	begin(); NETWORK(0x3b, 0xa5,3,2,1,1);
	REJECTED(7, 0xa4, 5, 5, 0, 0x80, 1, 0);
	begin(); NETWORK(0x3b, 0xa1,20,2,1,1);
	REJECTED(7, 0xa4, 5, 5, 0, 0x80, 1, 2);
	begin(); NETWORK(0x3b, 0xa1,3,2,2,1);
	REJECTED(7, 0xa4, 5, 5, 0, 0x80, 1, 2);
	begin(); NETWORK(0x3b, 0xa2,3,2,1,6);
	REJECTED(8, 0xa4, 6, 2, 1, 6, 0x80, 1, 1);
	begin(); NETWORK(0x3b, 0xa1,3,2,1,6);
	REJECTED(8, 0xa4, 6, 2, 1, 6, 0x80, 1, 2);
	begin(); NETWORK(0x3b, 0xa1,6,2,1,6,2,1,0x0e);
	REJECTED(8, 0xa4, 6, 2, 1, 6, 0x81, 1, 1);
	begin(); NETWORK(0x3b, 0xa1,9,2,1,6,0x80,1,2,2,1,0x3c);
	REJECTED(8, 0xa4, 6, 2, 1, 6, 0x81, 1, 7);
	begin(); NETWORK(0x3b, 0xa1,8,2,1,6,0x80,0,2,1,0x3c);
	REJECTED(8, 0xa4, 6, 2, 1, 6, 0x81, 1, 5);
	begin(); NETWORK(0x3b, 0xa1,6,2,1,6,2,1,0x3c);
	REJECTED(8, 0xa4, 6, 2, 1, 6, 0x81, 1, 2);
	begin(); NETWORK(0x3b, 0xa1,13,2,1,6,2,1,0x3c,0x30,5,4,1,15,4,0);
	REJECTED(8, 0xa4, 6, 2, 1, 6, 0x81, 1, 2);
	begin(); NETWORK(0x3b, 0xa1,0x80,2,1,6);
	REJECTED(7, 0xa4, 5, 5, 0, 0x80, 1, 2);
	begin(); network(0x3b, NULL, 0); /* no component at all */
	EXPECT(0x8b, 0x2a, 8, 2, 0xe0, 0x80 | 29);
	assert(!results && !open_session());
	begin(); NETWORK(0x3a, REQUEST(1, 'A')); /* a FACILITY without a session */
	EXPECT(0x8b, 0x2a, 8, 2, 0xe0, 0x80 | 98);
	assert(!results && !open_session());

	/* Every truncation and any octets: answered or shown, and nothing stays behind. */
	static const uint8_t whole[] = {REQUEST(5, 'A')};
	srand(3);
	for (unsigned i = 0; i < 20000; i++) {
		uint8_t f[sizeof(whole)];
		size_t n = i < sizeof(whole) ? i : 1 + (size_t)rand() % sizeof(whole);
		memcpy(f, whole, sizeof(f));
		if (i >= sizeof(whole))
			for (unsigned k = 0; k < 1 + i % 3; k++)
				f[(size_t)rand() % n] = (uint8_t)rand();
		begin();
		uint8_t *exact = malloc(n ? n : 1);
		assert(exact);
		memcpy(exact, f, n);
		network(0x3b, exact, n);
		free(exact);
		assert(messages || results);
		if (open_session())
			feed(GSM48_MMSS_REL_IND, NULL, 0);
	}
	osmo_timers_update();
}

/* A network of phase 1 gets the code again as processUnstructuredSS-Data, once. */
static void old_network(void) {
	const uint8_t reject[] = {0x8b,0x2a,0x1c,8,0xa4,6,2,1,5,0x81,1,1};
	const uint8_t no_id[] = {0x8b,0x2a,0x1c,7,0xa4,5,5,0,0x81,1,1};
	const uint8_t cause[] = {0x8b,0x2a,8,2,0x80,0x80 | 29};
	const uint8_t both[] = {0x8b,0x2a,8,3,0,0x80,0x80 | 29};
	const struct { const uint8_t *p; size_t n; } refusals[] = {
		{reject, sizeof(reject)}, {no_id, sizeof(no_id)}, {cause, sizeof(cause)}, {both, sizeof(both)}};
	const uint8_t answer[] = {0x9b,0x2a,0x1c,19,0xa2,17,2,1,5,0x30,12,2,1,0x13,0x16,7,'S','a','l','d','o','\r','5'};

	for (unsigned i = 0; i < sizeof(refusals) / sizeof(refusals[0]); i++) {
		start();
		messages = connections_released = 0;
		after(40);
		feed_any(ref, GSM48_MMSS_DATA_IND, refusals[i].p, refusals[i].n);
		assert(!results && open_session() && connections_released == 1);
		feed(GSM48_MMSS_EST_CNF, NULL, 0);
		EXPECT(0x1b,0x3b,0x1c,15,0xa1,13,2,1,5,2,1,0x13,0x16,5,'*','1','0','0','#');
		assert(messages == 1);
		after(40);
		if (i % 2) {
			feed_any(ref, GSM48_MMSS_DATA_IND, refusals[i].p, refusals[i].n);
			assert(messages == 1 && results == 1 && status == -ECONNRESET && !more);
		} else {
			feed(GSM48_MMSS_DATA_IND, answer, sizeof(answer));
			assert(results == 1 && !status && !more && !strcmp(text, "Saldo\n5"));
		}
		assert(!open_session());
	}
	/* Another refusal, and one of an answer to the network's question, is the end. */
	const uint8_t other[] = {0x8b,0x2a,0x1c,8,0xa4,6,2,1,5,0x81,1,2};
	start();
	feed(GSM48_MMSS_DATA_IND, other, sizeof(other));
	assert(results == 1 && status && !open_session());
}

static void encoding(void) {
	uint8_t data[SIEGSM_USSD_OCTETS];
	size_t n;
	char long_text[200], back[SIEGSM_USSD_TEXT];
	assert(!siegsm_ussd_encode("1234567", data, &n) && n == 7 &&
	       !memcmp(data, (uint8_t[]){0x31,0xd9,0x8c,0x56,0xb3,0xdd,0x1a}, 7));
	assert(!siegsm_ussd_encode("12345678", data, &n) && n == 7);
	for (unsigned len = 1; len <= 182; len++) {
		memset(long_text, 'a' + (int)(len % 26), len);
		long_text[len] = 0;
		assert(!siegsm_ussd_encode(long_text, data, &n) && n == (len * 7 + 7) / 8);
		assert(!siegsm_ussd_decode(15, data, n, back) && !strcmp(back, long_text));
	}
	long_text[0] = '{'; /* two septets */
	assert(siegsm_ussd_encode(long_text, data, &n) == -E2BIG);
	assert(siegsm_ussd_encode("\xc3", data, &n) == -EILSEQ);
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
	osmo_l23_ussd_init();
	osmo_l23_ussd_callback(result);
	assert(osmo_l23_ussd_send(0, "*100#") == -EINVAL);
	assert(osmo_l23_ussd_send(42, "*100") == -EINVAL);
	assert(osmo_l23_ussd_send(42, "*A#") == -EINVAL);
	fdn = -EACCES;
	assert(osmo_l23_ussd_send(42, "*100#") == -EACCES);
	fdn = 0;
	assert(osmo_l23_ussd_send(42, "*100#") == 0);
	osmo_select_main(1);
	assert(results == 1 && status == -ENOTCONN);
	llist_add(&phone->entity, &ms_list);

	/* 80 Cyrillic letters with BER long-form lengths. */
	start();
	uint8_t answer[185] = {
		0x8b,0x2a,0x1c,181,0xa2,0x81,178,2,1,5,0x30,0x81,172,2,1,0x3b,
		0x30,0x81,166,4,1,0x48,4,0x81,160
	};
	for (unsigned i = 25; i < sizeof(answer); i += 2) {
		answer[i] = 4;
		answer[i + 1] = 0x11;
	}
	feed(GSM48_MMSS_DATA_IND, answer, sizeof(answer));
	assert(results == 1 && !status && !more && strlen(text) == 160);
	for (unsigned i = 0; i < 160; i += 2)
		assert(!memcmp(text + i, "Б", 2));
	assert(llist_empty(&phone->trans_list));

	start();
	const uint8_t prompt[] = {
		0x8b,0x3a,16,0xa1,14,2,1,7,2,1,0x3c,0x30,6,4,1,15,4,1,'?'
	};
	feed(GSM48_MMSS_DATA_IND, prompt, sizeof(prompt));
	assert(results == 1 && more && !status && !strcmp(text, "?"));
	assert(osmo_l23_ussd_reply(42, "1") == 0);
	assert(osmo_l23_ussd_reply(42, "2") == -EBUSY);
	osmo_select_main(1);
	const uint8_t reply[] = {
		0x0b,0x3a,18,0xa2,16,2,1,7,0x30,11,2,1,0x3c,0x30,6,4,1,15,4,1,'1'
	};
	assert(sent_len == sizeof(reply) && !memcmp(sent, reply, sent_len));
	feed(GSM48_MMSS_DATA_IND, answer, sizeof(answer));
	assert(results == 2 && !status && !more && strlen(text) == 160);

	start();
	assert(osmo_l23_ussd_cancel(42) == 0);
	osmo_select_main(1);
	assert(results == 1 && status == -ECANCELED && !more && !text[0]);
	assert(sent_len == 2 && sent[1] == 0x2a && llist_empty(&phone->trans_list));

	start();
	after(59);
	assert(!results);
	after(2);
	assert(results == 1 && status == -ETIMEDOUT && !more && !text[0]);
	assert(llist_empty(&phone->trans_list));
	start();
	feed(GSM48_MMSS_ERR_IND, NULL, 0);
	assert(results == 1 && status == -ECONNRESET && !text[0]);

	assert(osmo_l23_ussd_send(42, "*100#") == 0);
	assert(osmo_l23_ussd_cancel(42) == 0);
	osmo_select_main(1);
	assert(results == 2 && status == -ECANCELED && llist_empty(&phone->trans_list));
	assert(siegsm_ussd_decode(0x48, answer, 1, text) == -EINVAL);
	assert(siegsm_ussd_decode(0x48, answer, 162, text) == -EINVAL);
	assert(siegsm_ussd_decode(0x44, answer, 2, text) == -ENOTSUP);
	assert(siegsm_ussd_decode(0x48, (uint8_t[]){0xd8,0}, 2, text) == 0 && !strcmp(text, "\xef\xbf\xbd"));
	const uint8_t padded[] = {0x31,0xd9,0x8c,0x56,0xb3,0xdd,0x1a};
	assert(!siegsm_ussd_decode(15, padded, sizeof(padded), text));
	assert(!strcmp(text, "1234567"));
	/* The other codings of TS 23.038 section 5, two of them with a language before the text. */
	const uint8_t gsm7[] = {0x20, 0x21, 0x2f, 0x41, 0x50, 0xf0, 0xf3};
	for (unsigned i = 0; i < sizeof(gsm7); i++)
		assert(!siegsm_ussd_decode(gsm7[i], padded, sizeof(padded), text) && !strcmp(text, "1234567"));
	assert(!siegsm_ussd_decode(0x10, (uint8_t[]){0x65,0x77,0x23,0x06,0x03}, 5, text) && !strcmp(text, "10"));
	assert(!siegsm_ussd_decode(0x10, padded, sizeof(padded), text) && !strcmp(text, "1234567"));
	assert(!siegsm_ussd_decode(0x11, (uint8_t[]){0x65,0x37,4,0x14,4,0x30}, 6, text) && !strcmp(text, "Да"));
	assert(siegsm_ussd_decode(0x11, (uint8_t[]){0x65,0x37}, 2, text) == -EINVAL);
	assert(!siegsm_ussd_decode(0x49, (uint8_t[]){4,0x14}, 2, text) && !strcmp(text, "Д"));
	from_the_network();
	broken();
	old_network();
	encoding();
	assert(siegsm_ussd_decode(0xf4, answer, 2, text) == -ENOTSUP);
	assert(siegsm_ussd_decode(0x60, answer, 2, text) == -ENOTSUP);
	return 0;
}
