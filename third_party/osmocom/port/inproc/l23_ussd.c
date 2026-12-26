/* SPDX-License-Identifier: MIT */
/* Queue phone commands onto the layer23 loop, which owns all SS transactions, and answer the
 * network's own requests and notifications (TS 24.090) as the EL71 does
 * (FW89's doc/hw/stock-sms-ussd.md). */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/mncc.h>
#include <osmocom/bb/mobile/transaction.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/select.h>
#include <osmocom/core/timer.h>
#include <osmocom/gsm/protocol/gsm_04_08.h>
#include <osmocom/gsm/protocol/gsm_04_80.h>
#include <siegsm/ussd.h>
#include <siegsm/l23/l23_ussd_hooks.h>
#include <siegsm/l23/osmo_l23_fdn.h>
#include <siegsm/l23/osmo_l23_ussd.h>

#define ANSWER_S 60 /* for the network's next step after a code or an answer of ours, EL71 A0D42AC0 */
#define REL_FACILITY_NOT_EXPECTED 98

enum command { NONE, START, REPLY, CANCEL };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct osmo_fd wake;
static int wake_fd = -1;
static uint32_t pending;
static enum command queued;
static bool can_reply;
static char code[L23_USSD_CODE];
static uint8_t answer[SIEGSM_USSD_OCTETS];
static size_t answer_n;
static uint32_t network_id;
static l23_ussd_result_fn result_fn;

/* Layer23 thread only. Keep the final result until SS releases the transaction.
 * A FACILITY with an invoke can instead prompt for a reply on the same SS. */
static struct osmo_timer_list timer;
static struct gsm_trans *active;
static bool asked; /* our code is out, as phase 2, and nothing has come back */
static bool prompted; /* the network waits for the user's answer, without a limit of ours */
static uint8_t invoke; /* the ID of its request */
static int status;
static char text[SIEGSM_USSD_TEXT];
_Static_assert(sizeof(text) <= L23_USSD_TEXT, "USSD callback buffer");

void osmo_l23_ussd_callback(l23_ussd_result_fn result) {
	pthread_mutex_lock(&lock);
	result_fn = result;
	pthread_mutex_unlock(&lock);
}

static void report(int rc, bool more) {
	pthread_mutex_lock(&lock);
	if (more && queued == CANCEL) {
		pthread_mutex_unlock(&lock);
		return;
	}
	l23_ussd_result_fn done = result_fn;
	uint32_t id = pending;
	can_reply = more;
	prompted = more;
	osmo_timer_del(&timer);
	if (!more) {
		if (queued == CANCEL)
			rc = -ECANCELED;
		queued = NONE;
		pending = 0;
	}
	pthread_mutex_unlock(&lock);
	if (id && done)
		done(id, rc, rc ? "" : text, more);
}

void l23_ussd_closed(struct gsm_trans *trans) {
	if (trans == active) {
		active = NULL;
		report(prompted ? -ECONNABORTED : status, false);
	}
}

void l23_ussd_released(struct gsm_trans *trans) {
	if (trans == active && status == -ECONNRESET && answer_n) {
		status = 0;
		text[0] = 0;
	}
}

bool l23_ussd_received(struct gsm_trans *trans, uint8_t dcs, const uint8_t *data, size_t bytes) {
	if (trans != active)
		return false;
	asked = false;
	status = siegsm_ussd_decode(dcs, data, bytes, text);
	return true;
}

bool l23_ussd_received_ia5(struct gsm_trans *trans, const uint8_t *data, size_t bytes) {
	if (trans != active)
		return false;
	size_t n = 0;
	for (; n < bytes && n < sizeof(text) - 1; n++)
		text[n] = data[n] == '\r' || data[n] == '\n' ? '\n' :
		          data[n] >= ' ' && data[n] < 0x7f     ? (char)data[n]
		                                               : '.';
	text[n] = 0;
	status = n ? 0 : -EINVAL;
	return true;
}

/* A network of phase 1 refuses the request: the same code goes out once as its own operation (EL71
 * A0DA1898, A0E314E8). MM keeps the channel, since the new connection is there before the old one
 * goes. */
void l23_ussd_refused(struct gsm_trans *trans, const uint8_t *facility, size_t bytes,
        const uint8_t *cause, size_t cause_bytes) {
	static const uint8_t problem[] = {0x81, 1, 1}; /* unrecognized operation */
	if (trans != active || !asked)
		return;
	asked = false;
	/* The octet with the location may be followed by one with the recommendation. */
	size_t at = cause_bytes && !(cause[0] & 0x80) ? 2 : 1;
	bool unknown = cause_bytes > at && (cause[at] & 0x7f) == GSM48_CC_CAUSE_FACILITY_REJ;
	unknown |= bytes > 5 && facility[0] == GSM0480_CTYPE_REJECT &&
	           !memcmp(facility + bytes - 3, problem, 3);
	if (!unknown)
		return;
	active = NULL;
	if (l23_ussd_begin(trans->ms, code, true, &active) < 0)
		active = trans; /* ends as refused */
	else
		osmo_timer_schedule(&timer, ANSWER_S, 0);
}

static void stop(int rc) {
	struct gsm_trans *trans = active;
	active = NULL;
	if (trans)
		l23_ussd_release(trans, 0, NULL, 0);
	report(rc, false);
}

/* --- Components, TS 24.080 section 3.6 --- */

#define PROBLEM(kind, code) ((kind) << 8 | (code))
enum problem {
	UNKNOWN_COMPONENT = PROBLEM(0x80, 0),
	MISTYPED_COMPONENT = PROBLEM(0x80, 1),
	BAD_STRUCTURE = PROBLEM(0x80, 2),
	UNKNOWN_OPERATION = PROBLEM(0x81, 1),
	MISTYPED_PARAMETER = PROBLEM(0x81, 2),
	UNKNOWN_LINK = PROBLEM(0x81, 5),
	UNEXPECTED_LINK = PROBLEM(0x81, 7),
};

struct bytes {
	const uint8_t *p;
	size_t n;
};

struct component {
	int invoke; /* or -1 */
	uint8_t operation, dcs;
	struct bytes text;
};

/* Takes the element with this tag off the front. */
static bool element(struct bytes *from, uint8_t tag, struct bytes *value) {
	if (from->n < 2 || from->p[0] != tag)
		return false;
	size_t head = from->p[1] == 0x81 ? 3 : 2;
	if (from->n < head || (head == 2 && from->p[1] >= 0x80))
		return false;
	size_t n = from->p[head - 1];
	if (n > from->n - head)
		return false;
	*value = (struct bytes){from->p + head, n};
	*from = (struct bytes){from->p + head + n, from->n - head - n};
	return true;
}

static bool octet(struct bytes *from, uint8_t tag, uint8_t *value) {
	struct bytes v;
	if (!element(from, tag, &v) || v.n != 1)
		return false;
	*value = *v.p;
	return true;
}

static int parse(struct bytes from, struct component *c) {
	struct bytes body, argument;
	uint8_t tag = from.n ? from.p[0] : 0, id;

	c->invoke = -1;
	if (tag < GSM0480_CTYPE_INVOKE || tag > GSM0480_CTYPE_REJECT)
		return UNKNOWN_COMPONENT;
	if (!element(&from, tag, &body) || !octet(&body, GSM0480_COMPIDTAG_INVOKE_ID, &id))
		return BAD_STRUCTURE;
	c->invoke = id;
	if (tag != GSM0480_CTYPE_INVOKE)
		return MISTYPED_COMPONENT;
	if (body.n && body.p[0] == GSM0480_COMPIDTAG_LINKED_ID)
		return octet(&body, GSM0480_COMPIDTAG_LINKED_ID, &id) ? UNEXPECTED_LINK : UNKNOWN_LINK;
	if (!octet(&body, GSM0480_OPERATION_CODE, &c->operation))
		return BAD_STRUCTURE;
	if (c->operation != GSM0480_OP_CODE_USS_REQUEST && c->operation != GSM0480_OP_CODE_USS_NOTIFY)
		return UNKNOWN_OPERATION;
	if (!element(&body, GSM_0480_SEQUENCE_TAG, &argument) ||
	        !octet(&argument, ASN1_OCTET_STRING_TAG, &c->dcs) ||
	        !element(&argument, ASN1_OCTET_STRING_TAG, &c->text) || !c->text.n ||
	        c->text.n > SIEGSM_USSD_OCTETS)
		return MISTYPED_PARAMETER;
	return 0;
}

static void reject(struct gsm_trans *trans, int id, int problem) {
	uint8_t c[] = {GSM0480_CTYPE_REJECT, 6, GSM0480_COMPIDTAG_INVOKE_ID, 1, (uint8_t)id,
	               (uint8_t)(problem >> 8), 1, (uint8_t)problem};
	if (id < 0) {
		const uint8_t none[] = {GSM0480_CTYPE_REJECT, 5, 5, 0, c[5], 1, c[7]};
		l23_ussd_release(trans, 0, none, sizeof(none));
	} else {
		l23_ussd_release(trans, 0, c, sizeof(c));
	}
}

static size_t error(uint8_t out[8], int id, uint8_t value) {
	memcpy(out, (uint8_t[]){GSM0480_CTYPE_RETURN_ERROR, 6, GSM0480_COMPIDTAG_INVOKE_ID, 1, (uint8_t)id,
	                        GSM_0480_ERROR_CODE_TAG, 1, value}, 8);
	return 8;
}

/* Puts tag and length in front of what p[0..n) holds; there is room for three octets. */
static size_t wrap(uint8_t *p, size_t n, uint8_t tag) {
	size_t head = n < 128 ? 2 : 3;
	memmove(p + head, p, n);
	p[0] = tag;
	p[1] = 0x81;
	p[head - 1] = (uint8_t)n;
	return n + head;
}

static size_t prefix(uint8_t *p, size_t n, uint8_t tag, uint8_t value) {
	memmove(p + 3, p, n);
	memcpy(p, (uint8_t[]){tag, 1, value}, 3);
	return n + 3;
}

static int reply(void) {
	uint8_t c[SIEGSM_USSD_OCTETS + 21];
	size_t n = answer_n;
	memcpy(c, answer, n);
	n = wrap(c, n, ASN1_OCTET_STRING_TAG);
	n = prefix(c, n, ASN1_OCTET_STRING_TAG, 0x0f);
	n = wrap(c, n, GSM_0480_SEQUENCE_TAG);
	n = prefix(c, n, GSM0480_OPERATION_CODE, GSM0480_OP_CODE_USS_REQUEST);
	n = wrap(c, n, GSM_0480_SEQUENCE_TAG);
	n = prefix(c, n, GSM0480_COMPIDTAG_INVOKE_ID, invoke);
	n = wrap(c, n, GSM0480_CTYPE_RETURN_RESULT);
	return l23_ussd_component(active, c, n);
}

/* Another session, or our own that is about to begin. */
static bool other_session(const struct gsm_trans *trans) {
	const struct gsm_trans *other;
	pthread_mutex_lock(&lock);
	bool own = pending != 0;
	pthread_mutex_unlock(&lock);
	llist_for_each_entry(other, &trans->ms->trans_list, entry)
		if (other != trans && other->protocol == GSM48_PDISC_NC_SS)
			return true;
	return own;
}

/* Ends the session with this component or cause, and tells the user. */
static void refuse(struct gsm_trans *trans, uint8_t cause, int id, int problem) {
	bool ours = trans == active;
	if (ours)
		active = NULL;
	if (cause)
		l23_ussd_release(trans, cause, NULL, 0);
	else
		reject(trans, id, problem);
	if (ours)
		report(prompted ? -ECONNABORTED : -EPROTO, false);
}

bool l23_ussd_invoked(struct gsm_trans *trans, const uint8_t *data, size_t bytes, bool opens) {
	struct component c = {0};
	uint8_t out[8];

	if (!opens && trans == active && bytes && data[0] != GSM0480_CTYPE_INVOKE)
		return false;
	if (!bytes) {
		refuse(trans, GSM48_CC_CAUSE_FACILITY_REJ, 0, 0);
		return true;
	}
	if (!opens && (trans != active || prompted)) {
		refuse(trans, REL_FACILITY_NOT_EXPECTED, 0, 0);
		return true;
	}
	int problem = parse((struct bytes){data, bytes}, &c);
	if (problem) {
		refuse(trans, 0, c.invoke, problem);
		return true;
	}
	if (opens && other_session(trans)) {
		l23_ussd_release(trans, 0, out, error(out, c.invoke, GSM0480_ERR_CODE_USSD_BUSY));
		return true;
	}
	active = trans;
	asked = false;
	if (siegsm_ussd_decode(c.dcs, c.text.p, c.text.n, text)) {
		osmo_timer_schedule(&timer, ANSWER_S, 0);
		if (l23_ussd_component(trans, out, error(out, c.invoke, GSM0480_ERR_CODE_UNKNOWN_ALPHABET)) < 0)
			stop(-EIO);
		return true;
	}
	invoke = (uint8_t)c.invoke;
	answer_n = 0;
	status = -ECONNRESET;
	bool request = c.operation == GSM0480_OP_CODE_USS_REQUEST;
	if (!request)
		l23_ussd_component(trans, (uint8_t[]){GSM0480_CTYPE_RETURN_RESULT, 3,
		                           GSM0480_COMPIDTAG_INVOKE_ID, 1, invoke}, 5);
	pthread_mutex_lock(&lock);
	if (!pending)
		pending = L23_USSD_NETWORK | (++network_id & (L23_USSD_NETWORK - 1));
	pthread_mutex_unlock(&lock);
	report(0, request);
	if (!request)
		osmo_timer_schedule(&timer, ANSWER_S, 0);
	return true;
}

static void timed_out(void *unused) {
	(void)unused;
	stop(-ETIMEDOUT);
}

static int submit(struct osmo_fd *ofd, unsigned what) {
	eventfd_t count;
	char request[L23_USSD_CODE];
	(void)what;
	if (eventfd_read(ofd->fd, &count) != 0)
		return 0;
	pthread_mutex_lock(&lock);
	enum command cmd = queued;
	queued = NONE;
	memcpy(request, code, sizeof(request));
	pthread_mutex_unlock(&lock);
	if (cmd == NONE)
		return 0;
	if (cmd == CANCEL) {
		stop(-ECANCELED);
		return 0;
	}
	if (llist_empty(&ms_list)) {
		stop(-ENOTCONN);
		return 0;
	}
	status = -ECONNRESET;
	int rc;
	if (cmd == START) {
		/* The network has not ended the session before. */
		struct gsm_trans *old = active;
		active = NULL;
		if (old)
			l23_ussd_release(old, 0, NULL, 0);
		answer_n = 0;
		osmo_timer_schedule(&timer, ANSWER_S, 0);
		struct osmocom_ms *ms = llist_first_entry(&ms_list, struct osmocom_ms, entity);
		asked = true;
		rc = l23_ussd_begin(ms, request, false, &active);
	} else if (!active) {
		return 0; /* it ended meanwhile, and that was told */
	} else {
		prompted = false;
		osmo_timer_schedule(&timer, ANSWER_S, 0);
		rc = reply();
	}
	/* A synchronous allocation failure can itself free the transaction
	 * and deliver its result. Never complete a newly queued session. */
	if (rc < 0 && osmo_timer_pending(&timer))
		stop(rc);
	return 0;
}

void osmo_l23_ussd_init(void) {
	pthread_mutex_lock(&lock);
	if (wake_fd < 0) {
		int fd = eventfd(0, EFD_NONBLOCK);
		if (fd >= 0) {
			osmo_timer_setup(&timer, timed_out, NULL);
			osmo_fd_setup(&wake, fd, OSMO_FD_READ, submit, NULL, 0);
			if (osmo_fd_register(&wake) == 0)
				wake_fd = fd;
			else
				close(fd);
		}
	}
	pthread_mutex_unlock(&lock);
}

static int enqueue(enum command cmd, uint32_t id, const char *str) {
	if (!id)
		return -EINVAL;
	uint8_t encoded[SIEGSM_USSD_OCTETS];
	size_t encoded_n = 0;
	int rc = 0;
	if (cmd == START) {
		if (id >= L23_USSD_NETWORK || !str || strlen(str) < 2 || strlen(str) >= sizeof(code) ||
		        strspn(str, "0123456789*#") != strlen(str) || (*str != '*' && *str != '#') ||
		        str[strlen(str) - 1] != '#')
			return -EINVAL;
		rc = osmo_l23_fdn_check(str);
	} else if (cmd == REPLY) {
		/* Not checked against fixed dialling (EL71 A09C8E3E). */
		rc = siegsm_ussd_encode(str, encoded, &encoded_n);
	}
	if (rc)
		return rc;
	pthread_mutex_lock(&lock);
	if (wake_fd < 0 || !result_fn)
		rc = -ENOTCONN;
	else if (cmd == START && pending)
		rc = -EBUSY;
	else if (cmd != START && id != pending)
		rc = -ENOENT;
	else if ((cmd == REPLY && !can_reply) || queued == CANCEL)
		rc = -EBUSY;
	else if (eventfd_write(wake_fd, 1) != 0)
		rc = -errno;
	else {
		if (cmd == START)
			strcpy(code, str);
		else if (cmd == REPLY) {
			memcpy(answer, encoded, encoded_n);
			answer_n = encoded_n;
		}
		queued = cmd;
		pending = id;
		can_reply = false;
	}
	pthread_mutex_unlock(&lock);
	return rc;
}

int osmo_l23_ussd_send(uint32_t id, const char *str) {
	return enqueue(START, id, str);
}

int osmo_l23_ussd_reply(uint32_t id, const char *str) {
	return enqueue(REPLY, id, str);
}

int osmo_l23_ussd_cancel(uint32_t id) {
	return enqueue(CANCEL, id, NULL);
}
