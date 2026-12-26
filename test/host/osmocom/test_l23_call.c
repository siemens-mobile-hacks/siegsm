/* SPDX-License-Identifier: MIT */
/* The real bridge, with a local layer23 subscriber. Drive its registered fd
 * only when the kernel marks it readable, just as the select loop does. */
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/bb/mobile/mncc.h>
#include <osmocom/bb/mobile/mncc_ms.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/select.h>
#include <osmocom/gsm/protocol/gsm_04_08.h>

#include <siegsm/l23/osmo_l23_call.h>

/* Fixed dialling's answer. */
static int fdn;
int osmo_l23_fdn_check(const char *number) { (void)number; return fdn; }

LLIST_HEAD(ms_list);
static struct osmocom_ms phone;
static struct osmo_fd *wake;
static int errors, answers, rejects, notifications;
static const char *expected_dial = "1002";
static int dials, holds, retrieves, disconnects;
static unsigned last_ref, invoke, legs;
static void (*join_deadline)(void *), (*hold_deadline)(void *);
static struct osmo_timer_list *join_list;
static struct gsm_call peer, listed;

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "line %d: %s\n", __LINE__, #expr); errors++; \
} } while (0)

static bool dropped[64]; /* the app's call list, by its absence */
static int releases;

struct gsm_call *get_call_ref(uint32_t ref) {
	return ref == peer.callref ? &peer : ref < 64 && !dropped[ref] ? &listed : NULL;
}

void osmo_timer_setup(struct osmo_timer_list *timer, void (*cb)(void *), void *data) {
	timer->cb = cb;
}

/* The two limits are told apart by their lengths. */
void osmo_timer_schedule(struct osmo_timer_list *timer, int seconds, int usec) {
	CHECK((seconds == 7 || seconds == 10) && !usec);
	if (seconds == 7) {
		join_deadline = timer->cb;
		join_list = timer;
	} else {
		CHECK(!hold_deadline);
		hold_deadline = timer->cb;
	}
}

void osmo_timer_del(struct osmo_timer_list *timer) {
	if (timer == join_list)
		join_deadline = NULL;
	else
		hold_deadline = NULL;
}
static char digits[32];

void osmo_fd_setup(struct osmo_fd *fd, int n, unsigned int when,
        int (*cb)(struct osmo_fd *, unsigned int), void *data, unsigned int priv) {
	*fd = (struct osmo_fd){.fd = n, .when = when, .cb = cb, .data = data, .priv_nr = priv};
}

int osmo_fd_register(struct osmo_fd *fd) {
	wake = fd;
	return 0;
}

static void dispatch(void) {
	struct pollfd fd = {.fd = wake->fd, .events = POLLIN};
	for (int i = 0; i < 16 && poll(&fd, 1, 0) == 1; i++)
		CHECK(wake->cb(wake, OSMO_FD_READ) == 0);
	CHECK(poll(&fd, 1, 0) == 0);
}

int mncc_call(struct osmocom_ms *ms, const char *number, enum gsm_call_type type) {
	dials++;
	CHECK(ms == &phone && strcmp(number, expected_dial) == 0 && type == GSM_CALL_T_VOICE);
	return 0;
}

int mncc_answer(struct osmocom_ms *ms) {
	answers++;
	return 0;
}

/* The call that the network has not mentioned yet. */
#define DIALLED 39
uint32_t mncc_dialled_ref(void) { return DIALLED; }

int mncc_dtmf(struct osmocom_ms *ms, char *d) {
	if (strlen(digits) + strlen(d) < sizeof(digits))
		strcat(digits, d);
	return 0;
}

void mncc_set_cause(struct gsm_mncc *m, int loc, int value) {
	m->cause.value = value;
}

int mncc_tx_to_cc(void *ms, int type, void *arg) {
	struct gsm_mncc *m = arg;
	last_ref = m->callref;
	if (type == MNCC_FACILITY_REQ) {
		uint8_t *f = (uint8_t *)m->facility.info;
		CHECK(m->callref == 8 && (m->fields & MNCC_F_FACILITY));
		CHECK(m->facility.len == 8 && f[4] != 0);
		CHECK(!memcmp(f, (uint8_t[]){0xa1, 6, 2, 1, f[4], 2, 1, 0x7c}, 8));
		invoke = f[4];
		return 0;
	}
	if (type == MNCC_HOLD_REQ || type == MNCC_RETRIEVE_REQ || type == MNCC_DISC_REQ) {
		CHECK(m->callref == 7 || m->callref == 8 || type == MNCC_DISC_REQ);
		if (type == MNCC_HOLD_REQ)
			holds++;
		else if (type == MNCC_RETRIEVE_REQ)
			retrieves++;
		else {
			CHECK(m->cause.value == GSM48_CC_CAUSE_NORM_CALL_CLEAR);
			disconnects++;
			legs |= m->callref == 7 || m->callref == 8 ? 1u << m->callref : 0;
		}
		return 0;
	}
	if (type == MNCC_REL_REQ && m->cause.value == GSM48_CC_CAUSE_NORM_CALL_CLEAR) {
		releases++;
		return 0;
	}
	CHECK(type == MNCC_REL_REQ && m->cause.value == GSM48_CC_CAUSE_USER_BUSY);
	rejects++;
	return 0;
}

/* As mncc_recv_internal(): a DISCONNECT without the progress indicator is released here. */
static int receive(struct osmocom_ms *ms, int type, void *arg) {
	struct gsm_mncc *m = arg;
	notifications++;
	if (m->callref < 64) {
		if (type == MNCC_SETUP_IND)
			dropped[m->callref] = false;
		else if (type == MNCC_REL_IND || type == MNCC_REL_CNF ||
		         (type == MNCC_DISC_IND && !((m->fields & MNCC_F_PROGRESS) && m->progress.descr == 8)))
			dropped[m->callref] = true;
	}
	return 0;
}

static void notify(int kind, unsigned ref) {
	struct gsm_mncc m = {.callref = ref};
	strcpy(m.calling.number, ref == 8 ? "1008" : "1001");
	int before = notifications;
	CHECK(phone.mncc_entity.mncc_recv(&phone, kind, &m) == 0);
	CHECK(notifications == before + 1);
}

/* The network's last words on a call that ended here: neither the app nor the user hears them. */
static void late(int kind, unsigned ref) {
	struct gsm_mncc m = {.callref = ref};
	struct l23_call old, new;
	int before = notifications;

	CHECK(osmo_l23_call_status(&old) == 0);
	CHECK(phone.mncc_entity.mncc_recv(&phone, kind, &m) == 0 && notifications == before);
	CHECK(osmo_l23_call_status(&new) == 0 && !memcmp(&old, &new, sizeof(old)));
}

/* CC's word on the radio link isn't for the app. */
static void radio_link(int kind) {
	struct gsm_mncc m = {0};
	int before = notifications;

	CHECK(phone.mncc_entity.mncc_recv(&phone, kind, &m) == 0 && notifications == before);
}

static int state(void) {
	struct l23_call c;
	CHECK(osmo_l23_call_status(&c) == 0);
	return c.state;
}

static void disconnect(unsigned ref, int progress, int cause) {
	struct gsm_mncc m = {.callref = ref, .fields = MNCC_F_CAUSE | (progress ? MNCC_F_PROGRESS : 0)};
	m.cause.value = cause;
	m.progress.descr = progress;
	CHECK(phone.mncc_entity.mncc_recv(&phone, MNCC_DISC_IND, &m) == 0);
}

static void alert(unsigned ref, int progress, int mode) {
	struct gsm_mncc m = {.callref = ref, .fields = MNCC_F_PROGRESS, .progress.descr = progress};
	phone.rrlayer.cd_now.mode = mode;
	CHECK(phone.mncc_entity.mncc_recv(&phone, MNCC_ALERT_IND, &m) == 0);
}

static bool in_band(void) {
	struct l23_call c;
	CHECK(osmo_l23_call_status(&c) == 0);
	return c.inband;
}

static bool is(int state, int cause) {
	struct l23_call c;
	CHECK(osmo_l23_call_status(&c) == 0);
	return c.state == state && c.cause == cause;
}

static void ask(int (*request)(void)) {
	CHECK(request() == 0);
	dispatch();
}

static void dial_to(unsigned ref, int then) {
	expected_dial = "1002";
	int before = dials;
	CHECK(osmo_l23_call_dial("1002") == 0);
	dispatch();
	CHECK(dials == before + 1 && state() == L23_CALL_DIALING);
	notify(MNCC_CALL_PROC_IND, ref);
	if (then)
		notify(then, ref);
}

/* DISCONNECT with progress indicator 8: the network's announcement is heard until End or the
 * network's RELEASE. */
static void announcements(void) {
	releases = 0;
	phone.rrlayer.cd_now.mode = GSM48_CMODE_SPEECH_V1;
	dial_to(40, 0);
	disconnect(40, 8, 17);
	CHECK(is(L23_CALL_ACTIVE, 17) && !dropped[40] && !releases);
	CHECK(osmo_l23_call_dtmf("1") == -EINVAL && osmo_l23_call_hold() == -EINVAL);
	int before = disconnects;
	ask(osmo_l23_call_hangup);
	CHECK(releases == 1 && last_ref == 40 && disconnects == before && dropped[40]);
	CHECK(is(L23_CALL_ENDED, 17));

	/* Dialled again before the old call's RELEASE COMPLETE, which is not the new call's. */
	expected_dial = "1002";
	CHECK(osmo_l23_call_dial("1002") == 0);
	dispatch();
	CHECK(releases == 2 && last_ref == 40); /* CC sends it once */
	late(MNCC_REL_CNF, 40);
	CHECK(state() == L23_CALL_DIALING);
	notify(MNCC_CALL_PROC_IND, 41);
	notify(MNCC_SETUP_CNF, 41);
	disconnect(41, 8, 0);
	CHECK(is(L23_CALL_ACTIVE, GSM48_CC_CAUSE_NORM_CALL_CLEAR));
	notify(MNCC_REL_IND, 41);
	CHECK(is(L23_CALL_ENDED, GSM48_CC_CAUSE_NORM_CALL_CLEAR) && releases == 2);

	/* Released at once: another indicator, no speech channel, on hold, our own DISCONNECT. */
	dial_to(42, MNCC_SETUP_CNF);
	disconnect(42, 1, 16);
	CHECK(is(L23_CALL_ENDED, 16) && dropped[42]);
	phone.rrlayer.cd_now.mode = GSM48_CMODE_SIGN;
	dial_to(43, 0);
	disconnect(43, 8, 17);
	CHECK(is(L23_CALL_ENDED, 17) && dropped[43]);
	phone.rrlayer.cd_now.mode = GSM48_CMODE_SPEECH_EFR;
	dial_to(44, MNCC_SETUP_CNF);
	notify(MNCC_HOLD_CNF, 44);
	disconnect(44, 8, 16);
	CHECK(is(L23_CALL_ENDED, 16) && dropped[44]);
	dial_to(45, MNCC_SETUP_CNF);
	ask(osmo_l23_call_hangup);
	CHECK(disconnects == before + 1 && last_ref == 45 && is(L23_CALL_ENDED, 16) && dropped[45]);
	disconnect(45, 8, 17);
	CHECK(releases == 3 && last_ref == 45 && is(L23_CALL_ENDED, 16));
	late(MNCC_REL_CNF, 45);

	/* A second caller during the announcement: answering releases the old call. */
	dial_to(46, MNCC_SETUP_CNF);
	disconnect(46, 8, 16);
	notify(MNCC_SETUP_IND, 47);
	CHECK(state() == L23_CALL_WAITING);
	int answered = answers, held = holds;
	ask(osmo_l23_call_answer);
	CHECK(releases == 4 && dropped[46] && answers == answered + 1 && holds == held);
	notify(MNCC_SETUP_COMPL_IND, 47);
	late(MNCC_REL_CNF, 46);
	CHECK(is(L23_CALL_ACTIVE, 0));
	notify(MNCC_REL_IND, 47);
}

static void join_reply(uint32_t ref, uint8_t component, uint8_t id) {
	struct gsm_mncc m = {.callref = ref};
	const uint8_t result[] = {component, 3, 2, 1, id};
	memcpy(m.facility.info, result, sizeof(result));
	m.facility.len = sizeof(result);
	CHECK(phone.mncc_entity.mncc_recv(&phone, MNCC_FACILITY_IND, &m) == 0);
}

static void conference(void) {
	CHECK(osmo_l23_call_join() == -EINVAL);
	notify(MNCC_SETUP_IND, 8);
	CHECK(osmo_l23_call_answer() == 0);
	dispatch();
	notify(MNCC_HOLD_CNF, 7);
	notify(MNCC_SETUP_COMPL_IND, 8);
	peer.callref = 7;
	peer.hold = true;
	CHECK(state() == L23_CALL_TWO && osmo_l23_call_join() == 0);
	dispatch();
	CHECK(state() == L23_CALL_JOINING && invoke != 0 && join_deadline);
	CHECK(osmo_l23_call_join() == -EBUSY);
	CHECK(osmo_l23_call_hold() == -EBUSY);
	join_reply(7, 0xa2, invoke);
	join_reply(8, 0xa2, invoke + 1);
	CHECK(state() == L23_CALL_JOINING && peer.hold);
	join_reply(8, 0xa3, invoke);
	CHECK(state() == L23_CALL_TWO && peer.hold && !join_deadline);
	CHECK(osmo_l23_call_join() == 0);
	dispatch();
	if (join_deadline)
		join_deadline(NULL);
	CHECK(state() == L23_CALL_TWO);
	uint8_t stale = invoke;
	CHECK(osmo_l23_call_join() == 0);
	dispatch();
	join_reply(8, 0xa2, stale);
	CHECK(state() == L23_CALL_JOINING);
	/* A lost link takes the network's answer with it; the calls come back as they were. */
	radio_link(L23_MNCC_LINK_LOST);
	CHECK(state() == L23_CALL_LOST && !join_deadline);
	CHECK(osmo_l23_call_join() == -EINVAL && osmo_l23_call_hold() == -EINVAL);
	CHECK(osmo_l23_call_dtmf("1") == -EINVAL && osmo_l23_call_dial("1002") == -EBUSY);
	radio_link(L23_MNCC_LINK_BACK);
	CHECK(state() == L23_CALL_TWO && peer.hold);
	CHECK(osmo_l23_call_join() == 0);
	dispatch();
	join_reply(8, 0xa2, invoke);
	CHECK(state() == L23_CALL_CONFERENCE && !peer.hold && !join_deadline);
	CHECK(osmo_l23_call_hold() == -EINVAL);
	CHECK(osmo_l23_call_hangup() == 0);
	dispatch();
	CHECK(disconnects == 2 && legs == ((1u << 7) | (1u << 8)));
	CHECK(state() == L23_CALL_ENDED && dropped[8]);
	late(MNCC_REL_CNF, 8);
	late(MNCC_REL_CNF, 7);
	notify(MNCC_SETUP_IND, 7);
	notify(MNCC_SETUP_COMPL_IND, 7);
}

static void waiting_calls(void) {
	struct l23_call status;

	notify(MNCC_SETUP_IND, 8);
	CHECK(state() == L23_CALL_WAITING && phone.settings.cw);
	CHECK(osmo_l23_call_status(&status) == 0 && !strcmp(status.number, "1008"));
	CHECK(osmo_l23_call_dtmf("1") == -EINVAL);
	notify(MNCC_SETUP_IND, 9);
	CHECK(!phone.settings.cw);
	notify(MNCC_REL_IND, 9);
	CHECK(state() == L23_CALL_WAITING);
	CHECK(osmo_l23_call_reject() == 0);
	dispatch();
	CHECK(last_ref == 8 && rejects == 1 && dropped[8]);
	late(MNCC_REL_CNF, 8);
	CHECK(state() == L23_CALL_ACTIVE);
	CHECK(osmo_l23_call_status(&status) == 0 && !strcmp(status.number, "1001"));
	notify(MNCC_SETUP_IND, 8);
	CHECK(osmo_l23_call_answer() == 0);
	dispatch();
	CHECK(last_ref == 7 && holds == 2 && answers == 1);
	notify(MNCC_HOLD_REJ, 7);
	CHECK(state() == L23_CALL_WAITING && answers == 1);
	CHECK(osmo_l23_call_answer() == 0);
	dispatch();
	notify(MNCC_REL_IND, 8);
	notify(MNCC_HOLD_CNF, 7);
	CHECK(answers == 1 && state() == L23_CALL_HELD);
	notify(MNCC_SETUP_IND, 8);
	CHECK(state() == L23_CALL_WAITING_HELD);
	notify(MNCC_REL_IND, 8);
	notify(MNCC_RETRIEVE_CNF, 7);
	notify(MNCC_SETUP_IND, 8);
	CHECK(osmo_l23_call_answer() == 0);
	dispatch();
	notify(MNCC_HOLD_CNF, 7);
	CHECK(answers == 2 && state() == L23_CALL_WAITING_HELD);
	notify(MNCC_SETUP_COMPL_IND, 8);
	CHECK(state() == L23_CALL_TWO);
	CHECK(osmo_l23_call_status(&status) == 0 && !strcmp(status.number, "1008"));
	CHECK(osmo_l23_call_hold() == 0);
	dispatch();
	CHECK(last_ref == 8);
	notify(MNCC_HOLD_CNF, 8);
	CHECK(last_ref == 7 && retrieves == 2);
	notify(MNCC_RETRIEVE_CNF, 7);
	CHECK(state() == L23_CALL_TWO);
	CHECK(osmo_l23_call_status(&status) == 0 && !strcmp(status.number, "1001"));
	notify(MNCC_REL_IND, 8);
	CHECK(state() == L23_CALL_ACTIVE);
	notify(MNCC_SETUP_IND, 8);
	CHECK(osmo_l23_call_answer() == 0);
	dispatch();
	notify(MNCC_HOLD_CNF, 7);
	notify(MNCC_SETUP_COMPL_IND, 8);
	notify(MNCC_DISC_IND, 8);
	notify(MNCC_REL_CNF, 8);
	CHECK(state() == L23_CALL_HELD);
	CHECK(osmo_l23_call_status(&status) == 0 && !strcmp(status.number, "1001"));
	notify(MNCC_RETRIEVE_CNF, 7);
}

/* A second number while call 7 is held: status and what is left when it ends. */
static bool party(int want, const char *number, int cause) {
	struct l23_call c;

	CHECK(osmo_l23_call_status(&c) == 0);
	return c.state == want && !strcmp(c.number, number) && c.cause == cause;
}

static void second(unsigned ref, int then) {
	int before = dials;

	dropped[ref] = false;
	expected_dial = "1008";
	CHECK(osmo_l23_call_dial("1008") == 0);
	CHECK(osmo_l23_call_dial("1008") == -EBUSY);
	dispatch();
	CHECK(dials == before + 1 && party(L23_CALL_DIALING_HELD, "1008", 0));
	CHECK(osmo_l23_call_dial("1008") == -EBUSY && osmo_l23_call_join() == -EINVAL &&
	      osmo_l23_call_hold() == -EINVAL && osmo_l23_call_retrieve() == -EINVAL);
	if (ref)
		notify(MNCC_CALL_PROC_IND, ref);
	if (then)
		notify(then, ref);
}

static void second_dial(void) {
	int ended = disconnects, back = retrieves, kept = holds, dialled = dials;

	CHECK(party(L23_CALL_ACTIVE, "1001", 0) && osmo_l23_call_dial("1008") == -EBUSY);
	ask(osmo_l23_call_hold);
	CHECK(osmo_l23_call_dial("1008") == -EBUSY); /* HOLD isn't confirmed */
	notify(MNCC_HOLD_CNF, 7);

	/* Busy, refused before CALL PROCEEDING, no answer, given up here: the held call is left. */
	second(50, 0);
	disconnect(50, 8, 17);
	CHECK(party(L23_CALL_HELD, "1001", 17));
	notify(MNCC_REL_CNF, 50);
	CHECK(party(L23_CALL_HELD, "1001", 17));
	second(0, 0);
	notify(MNCC_REL_IND, 51);
	CHECK(party(L23_CALL_HELD, "1001", GSM48_CC_CAUSE_NORM_CALL_CLEAR));
	second(52, MNCC_ALERT_IND);
	CHECK(party(L23_CALL_ALERTING_HELD, "1008", 0));
	ask(osmo_l23_call_hangup);
	CHECK(disconnects == ended + 1 && last_ref == 52);
	CHECK(party(L23_CALL_HELD, "1001", GSM48_CC_CAUSE_NORM_CALL_CLEAR));
	late(MNCC_REL_CNF, 52);
	int before = releases;
	second(0, 0); /* no word from the network yet */
	ask(osmo_l23_call_hangup);
	CHECK(releases == before + 1 && last_ref == DIALLED);
	CHECK(party(L23_CALL_HELD, "1001", GSM48_CC_CAUSE_NORM_CALL_CLEAR));
	late(MNCC_REL_IND, DIALLED);

	/* The radio link is lost: no dial then, and a second one that was being dialled is over. */
	radio_link(L23_MNCC_LINK_LOST);
	CHECK(state() == L23_CALL_LOST && osmo_l23_call_dial("1008") == -EBUSY);
	radio_link(L23_MNCC_LINK_BACK);
	second(54, MNCC_ALERT_IND);
	radio_link(L23_MNCC_LINK_LOST);
	disconnect(54, 0, 47);
	CHECK(state() == L23_CALL_LOST);
	radio_link(L23_MNCC_LINK_BACK);
	CHECK(party(L23_CALL_HELD, "1001", 47));

	/* The held call goes on without that cause, and has its tones. */
	ask(osmo_l23_call_retrieve);
	notify(MNCC_RETRIEVE_CNF, 7);
	CHECK(party(L23_CALL_ACTIVE, "1001", 0) && osmo_l23_call_dtmf("1") == 0);
	dispatch();
	ask(osmo_l23_call_hold);
	notify(MNCC_HOLD_CNF, 7);

	/* The held party hangs up while the second is dialled: that call goes on alone. */
	second(53, MNCC_ALERT_IND);
	notify(MNCC_REL_IND, 7);
	CHECK(party(L23_CALL_ALERTING, "1008", 0));
	notify(MNCC_SETUP_CNF, 53);
	CHECK(party(L23_CALL_ACTIVE, "1008", 0));
	notify(MNCC_REL_IND, 53);

	/* Answered: swap, join and end as with a second caller. No third number. */
	notify(MNCC_SETUP_IND, 7);
	notify(MNCC_SETUP_COMPL_IND, 7);
	ask(osmo_l23_call_hold);
	notify(MNCC_HOLD_CNF, 7);
	second(8, MNCC_ALERT_IND);
	notify(MNCC_SETUP_IND, 9);
	CHECK(!phone.settings.cw && party(L23_CALL_ALERTING_HELD, "1008", 0));
	notify(MNCC_REL_IND, 9);
	notify(MNCC_SETUP_CNF, 8);
	CHECK(party(L23_CALL_TWO, "1008", 0) && osmo_l23_call_dial("1008") == -EBUSY);
	ask(osmo_l23_call_hold);
	notify(MNCC_HOLD_CNF, 8);
	notify(MNCC_RETRIEVE_CNF, 7);
	CHECK(party(L23_CALL_TWO, "1001", 0) && holds == kept + 4 && retrieves == back + 2);
	ask(osmo_l23_call_hold);
	notify(MNCC_HOLD_CNF, 7);
	notify(MNCC_RETRIEVE_CNF, 8);
	peer.callref = 7;
	peer.hold = true;
	ask(osmo_l23_call_join);
	join_reply(8, 0xa2, invoke);
	CHECK(state() == L23_CALL_CONFERENCE);
	notify(MNCC_REL_IND, 8);
	CHECK(party(L23_CALL_ACTIVE, "1001", 0));

	/* The rest counts from the start. */
	expected_dial = "1002";
	disconnects = ended;
	dials = dialled;
	digits[0] = '\0';
}

static void expire(void) {
	void (*deadline)(void *) = hold_deadline;

	CHECK(deadline);
	hold_deadline = NULL;
	if (deadline)
		deadline(NULL);
}

/* No answer to HOLD or RETRIEVE: the calls stay as they were and the next request goes out. */
static void unanswered(void) {
	struct l23_call status;
	int held = holds, back = retrieves, taken = answers;

	CHECK(state() == L23_CALL_ACTIVE && !hold_deadline);
	CHECK(osmo_l23_call_hold() == 0);
	dispatch();
	CHECK(holds == held + 1 && osmo_l23_call_hold() == -EBUSY);
	expire();
	CHECK(state() == L23_CALL_ACTIVE && osmo_l23_call_hold() == 0);
	dispatch();
	CHECK(holds == held + 2);
	notify(MNCC_HOLD_CNF, 7);
	CHECK(state() == L23_CALL_HELD && !hold_deadline);
	CHECK(osmo_l23_call_retrieve() == 0);
	dispatch();
	CHECK(osmo_l23_call_retrieve() == -EBUSY);
	notify(MNCC_RETRIEVE_REJ, 7);
	CHECK(state() == L23_CALL_HELD && !hold_deadline && osmo_l23_call_retrieve() == 0);
	dispatch();
	expire();
	CHECK(state() == L23_CALL_HELD && osmo_l23_call_retrieve() == 0);
	dispatch();
	CHECK(retrieves == back + 3);
	notify(MNCC_RETRIEVE_CNF, 7);

	/* A second caller can be answered after a HOLD that got lost. */
	notify(MNCC_SETUP_IND, 8);
	CHECK(osmo_l23_call_answer() == 0);
	dispatch();
	expire();
	CHECK(state() == L23_CALL_WAITING && osmo_l23_call_answer() == 0);
	dispatch();
	notify(MNCC_HOLD_CNF, 7);
	CHECK(answers == taken + 1 && !hold_deadline);
	notify(MNCC_SETUP_COMPL_IND, 8);

	/* A swap whose second half gets no answer: both on hold, the limit runs from the start. */
	CHECK(osmo_l23_call_hold() == 0);
	dispatch();
	notify(MNCC_HOLD_CNF, 8);
	CHECK(retrieves == back + 4 && hold_deadline);
	expire();
	CHECK(osmo_l23_call_status(&status) == 0 && !strcmp(status.number, "1008"));
	CHECK(osmo_l23_call_retrieve() == 0);
	dispatch();
	notify(MNCC_RETRIEVE_CNF, 8);
	CHECK(state() == L23_CALL_TWO);
	notify(MNCC_REL_IND, 8);
	notify(MNCC_RETRIEVE_CNF, 7);
	CHECK(state() == L23_CALL_ACTIVE);

	/* The call ends while it waits. */
	CHECK(osmo_l23_call_hold() == 0);
	dispatch();
	notify(MNCC_SETUP_IND, 8);
	notify(MNCC_REL_IND, 8);
	CHECK(!hold_deadline);
}

/* The app refuses a data call: no ringing, and a call that is being dialled goes on. */
static void data_call(void) {
	struct gsm_mncc offer = {.callref = 60, .fields = MNCC_F_BEARER_CAP};
	int before = state();

	offer.bearer_cap.transfer = GSM48_BCAP_ITCAP_FAX_G3;
	CHECK(phone.mncc_entity.mncc_recv(&phone, MNCC_SETUP_IND, &offer) == 0);
	CHECK(state() == before);
	notify(MNCC_REL_CNF, 60);
	CHECK(state() == before);
}

/* The network refused the card (reject causes 2, 3 and 6): its data stay, sim_valid goes. */
static void refused_card(void) {
	static const uint8_t ecc[] = {0x54, 0xf6, 0xff};
	int before = dials;

	notify(MNCC_REL_IND, 62);
	osmo_l23_call_set_sim_ecc(ecc, sizeof(ecc));
	phone.subscr.sim_valid = false;
	strcpy(phone.subscr.imsi, "001010000000001");
	phone.mmlayer.substate = GSM48_MM_SST_NO_IMSI;
	phone.cellsel.state = GSM322_C7_CAMPED_ANY_CELL;
	expected_dial = "emerg";
	CHECK(osmo_l23_call_dial_limited("1002") == -ENETUNREACH);
	CHECK(osmo_l23_call_dial_limited("999") == -ENETUNREACH);
	phone.subscr.sim_pin_required = true;
	CHECK(osmo_l23_call_dial_limited("112") == -ENETUNREACH);
	phone.subscr.sim_pin_required = false;
	phone.cellsel.state = GSM322_C6_ANY_CELL_SEL;
	CHECK(osmo_l23_call_dial_limited("112") == -ENETUNREACH);
	phone.cellsel.state = GSM322_C3_CAMPED_NORMALLY;
	CHECK(osmo_l23_call_dial_limited("456") == 0);
	dispatch();
	CHECK(dials == before + 1 && state() == L23_CALL_DIALING);
	notify(MNCC_CALL_PROC_IND, 63);
	notify(MNCC_REL_CNF, 63);
	phone.cellsel.state = GSM322_C7_CAMPED_ANY_CELL;
	CHECK(osmo_l23_call_dial_limited("112") == 0);
	dispatch();
	CHECK(dials == before + 2 && state() == L23_CALL_DIALING);
}

int main(void) {
	struct l23_call status;
	CHECK(osmo_l23_call_answer() == -ENOTCONN);
	phone.started = true;
	phone.subscr.sim_valid = true;
	phone.mncc_entity.mncc_recv = receive;
	llist_add(&phone.entity, &ms_list);
	osmo_l23_call_init();
	if (!wake)
		return 1;
	dispatch();
	CHECK(state() == L23_CALL_NONE);
	CHECK(osmo_l23_call_dial("1002") == 0);
	CHECK(osmo_l23_call_dial("1002") == -EBUSY);
	notify(MNCC_SETUP_IND, 7);
	dispatch();
	CHECK(dials == 0);
	CHECK(state() == L23_CALL_INCOMING);
	CHECK(osmo_l23_call_answer() == 0);
	dispatch();
	CHECK(answers == 1 && state() == L23_CALL_INCOMING);
	notify(MNCC_SETUP_COMPL_IND, 7);
	CHECK(state() == L23_CALL_ACTIVE);
	CHECK(osmo_l23_call_retrieve() == -EINVAL);
	CHECK(osmo_l23_call_hold() == 0);
	dispatch();
	CHECK(holds == 1 && state() == L23_CALL_ACTIVE);
	notify(MNCC_HOLD_CNF, 7);
	CHECK(osmo_l23_call_dtmf("3") == -EINVAL);
	CHECK(osmo_l23_call_retrieve() == 0);
	dispatch();
	CHECK(retrieves == 1);
	CHECK(state() == L23_CALL_HELD);
	CHECK(osmo_l23_call_dial("1002") == -EBUSY);
	notify(MNCC_RETRIEVE_CNF, 7);
	CHECK(state() == L23_CALL_ACTIVE);
	waiting_calls();
	unanswered();
	second_dial();
	conference();
	CHECK(state() == L23_CALL_ACTIVE);
	notify(MNCC_HOLD_CNF, 7);
	CHECK(osmo_l23_call_hangup() == 0);
	dispatch();
	CHECK(disconnects == 3 && last_ref == 7 && state() == L23_CALL_ENDED);
	late(MNCC_REL_IND, 7);
	CHECK(osmo_l23_call_clear() == 0);
	dispatch();
	notify(MNCC_SETUP_IND, 9);
	CHECK(osmo_l23_call_reject() == 0);
	dispatch();
	CHECK(rejects == 2 && state() == L23_CALL_NONE);
	CHECK(dropped[9]);
	/* Another caller before that one's RELEASE COMPLETE. */
	notify(MNCC_SETUP_IND, 12);
	late(MNCC_REL_CNF, 9);
	CHECK(state() == L23_CALL_INCOMING);
	CHECK(osmo_l23_call_reject() == 0);
	dispatch();
	late(MNCC_REL_CNF, 12);
	CHECK(rejects == 3 && state() == L23_CALL_NONE);

	CHECK(osmo_l23_call_dial("1002") == 0);
	dispatch();
	CHECK(state() == L23_CALL_DIALING);
	CHECK(dials == 1);
	CHECK(osmo_l23_call_dial("1002") == -EBUSY);
	notify(MNCC_CALL_PROC_IND, 10);
	notify(MNCC_REL_CNF, 9);
	CHECK(state() == L23_CALL_DIALING);
	notify(MNCC_ALERT_IND, 10);
	CHECK(state() == L23_CALL_ALERTING && !in_band());
	alert(10, 1, GSM48_CMODE_SPEECH_V1); /* another indicator */
	CHECK(!in_band());
	alert(10, 8, GSM48_CMODE_SIGN); /* no channel to hear it on */
	CHECK(!in_band());
	alert(10, 8, GSM48_CMODE_SPEECH_V1);
	CHECK(state() == L23_CALL_ALERTING && in_band());
	notify(MNCC_SETUP_CNF, 10);
	CHECK(state() == L23_CALL_ACTIVE);
	CHECK(osmo_l23_call_dtmf("1") == 0);
	CHECK(osmo_l23_call_dtmf("2") == 0);
	for (int i = 0; i < 5; i++)
		CHECK(osmo_l23_call_dtmf("*") == 0);
	CHECK(osmo_l23_call_hangup() == 0);
	CHECK(osmo_l23_call_dtmf("#") == -EBUSY);
	dispatch();
	CHECK(strcmp(digits, "12*****") == 0);
	CHECK(disconnects == 4 && last_ref == 10 && state() == L23_CALL_ENDED);
	CHECK(osmo_l23_call_dtmf("#") == -EINVAL);
	CHECK(osmo_l23_call_hangup() == 0); /* END again */
	dispatch();
	CHECK(disconnects == 4);
	late(MNCC_REL_CNF, 10);
	notify(MNCC_SETUP_IND, 11);
	notify(MNCC_SETUP_COMPL_IND, 11);
	dispatch();
	CHECK(strcmp(digits, "12*****") == 0);
	notify(MNCC_REL_CNF, 11);
	CHECK(state() == L23_CALL_ENDED);
	CHECK(osmo_l23_call_dial("1002") == 0);
	notify(MNCC_SETUP_IND, 12);
	notify(MNCC_REL_IND, 12);
	dispatch();
	CHECK(dials == 1 && state() == L23_CALL_ENDED);
	announcements();
	expected_dial = "1002";
	dials = 1;
	CHECK(!osmo_l23_call_emergency("+112") && !osmo_l23_call_emergency("1120"));
	CHECK(!osmo_l23_call_emergency("*112#") && !osmo_l23_call_emergency("911 "));
	CHECK(osmo_l23_call_dial("emerg") == -EINVAL);
	const uint8_t sim[] = {0x54, 0xf6, 0xff, 0x21, 0x43, 0x65, 0xff, 0xff, 0xff,
	                       0x54, 0xfa, 0xff, 0xf7, 0xf7, 0xff, 0x87, 0xf9, 0xff};
	const uint8_t device[] = {0x87, 0xf9, 0x32, 0x54};
	osmo_l23_call_set_device_ecc(device);
	CHECK(osmo_l23_call_emergency("789") && osmo_l23_call_emergency("2345"));
	osmo_l23_call_set_sim_ecc(NULL, 0);
	CHECK(osmo_l23_call_emergency("789") && !osmo_l23_call_emergency("234"));
	osmo_l23_call_set_device_ecc(NULL);
	osmo_l23_call_set_sim_ecc(sim, 2);
	CHECK(!osmo_l23_call_emergency("456"));
	osmo_l23_call_set_sim_ecc(sim, sizeof(sim));
	CHECK(osmo_l23_call_emergency("456") && osmo_l23_call_emergency("123456"));
	CHECK(!osmo_l23_call_emergency("45") && !osmo_l23_call_emergency("4567"));
	CHECK(!osmo_l23_call_emergency("7") && !osmo_l23_call_emergency("789"));
	CHECK(!osmo_l23_call_emergency("") && !osmo_l23_call_emergency(NULL));
	CHECK(osmo_l23_call_dial("456") == 0);
	osmo_l23_call_set_sim_ecc(NULL, 0);
	dispatch();
	CHECK(dials == 1 && !osmo_l23_call_emergency("456"));
	expected_dial = "emerg";
	CHECK(osmo_l23_call_dial("112") == 0);
	dispatch();
	CHECK(dials == 2 && state() == L23_CALL_DIALING);
	CHECK(osmo_l23_call_status(&status) == 0 && !strcmp(status.number, "112"));
	notify(MNCC_CALL_PROC_IND, 13);
	notify(MNCC_REL_CNF, 13);
	CHECK(osmo_l23_call_dial("911") == 0);
	dispatch();
	CHECK(dials == 3 && state() == L23_CALL_DIALING);
	CHECK(osmo_l23_call_status(&status) == 0 && !strcmp(status.number, "911"));
	notify(MNCC_CALL_PROC_IND, 14);
	notify(MNCC_REL_CNF, 14);
	osmo_l23_call_set_sim_ecc(sim, sizeof(sim));
	/* Fixed dialling: also when it is switched on, or the card is changed, before the thread dials.
	 * Emergency numbers always pass. */
	fdn = -EACCES;
	CHECK(osmo_l23_call_dial("1002") == -EACCES);
	fdn = -EAGAIN;
	CHECK(osmo_l23_call_dial("1002") == -EAGAIN);
	fdn = 0;
	CHECK(osmo_l23_call_dial("1002") == 0);
	fdn = -EACCES;
	dispatch();
	CHECK(dials == 3);
	CHECK(osmo_l23_call_dial("456") == 0);
	dispatch();
	fdn = 0;
	CHECK(dials == 4 && state() == L23_CALL_DIALING);
	CHECK(osmo_l23_call_status(&status) == 0 && !strcmp(status.number, "456"));
	notify(MNCC_CALL_PROC_IND, 15);
	notify(MNCC_REL_CNF, 15);
	CHECK(osmo_l23_call_dial_no_sim("999") == -ENETUNREACH);
	CHECK(osmo_l23_call_dial_limited("456") == -ENETUNREACH);
	phone.cellsel.state = GSM322_C7_CAMPED_ANY_CELL;
	phone.cellsel.sel_si.si3 = 1;
	phone.mmlayer.state = GSM48_MM_ST_MM_IDLE;
	phone.mmlayer.substate = GSM48_MM_SST_LIMITED_SERVICE;
	phone.cellsel.selected = 1;
	CHECK(osmo_l23_call_dial_limited("1002") == -ENETUNREACH);
	CHECK(osmo_l23_call_dial_limited("999") == -ENETUNREACH);
	CHECK(osmo_l23_call_dial_limited("456") == 0);
	/* The card is taken out, its numbers go too. */
	phone.subscr.sim_valid = false;
	osmo_l23_call_set_sim_ecc(NULL, 0);
	dispatch();
	CHECK(dials == 4);
	CHECK(osmo_l23_call_dial("456") == -ENETUNREACH);
	phone.cellsel.selected = 0;
	phone.mmlayer.substate = GSM48_MM_SST_NO_IMSI;
	CHECK(osmo_l23_call_dial_no_sim("999") == -ENETUNREACH);
	phone.cellsel.selected = 1;
	phone.cellsel.sel_si.si3 = 0;
	CHECK(osmo_l23_call_dial_no_sim("999") == -ENETUNREACH);
	phone.cellsel.sel_si.si3 = 1;
	CHECK(osmo_l23_call_dial_no_sim("456") == -ENETUNREACH);
	CHECK(osmo_l23_call_dial_no_sim("9990") == -ENETUNREACH);
	CHECK(osmo_l23_call_dial_no_sim("+999") == -ENETUNREACH);
	phone.subscr.sim_pin_required = true;
	CHECK(osmo_l23_call_dial_no_sim("999") == -ENETUNREACH);
	phone.subscr.sim_pin_required = false;
	CHECK(osmo_l23_call_dial_no_sim("999") == 0);
	phone.subscr.sim_valid = true;
	dispatch();
	CHECK(dials == 4);
	phone.subscr.sim_valid = false;
	CHECK(osmo_l23_call_dial_no_sim("999") == 0);
	phone.cellsel.selected = 0;
	dispatch();
	CHECK(dials == 4);
	phone.cellsel.selected = 1;
	const char *const defaults[] = {"000", "08", "110", "112", "118", "119", "911", "999"};
	for (unsigned i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
		CHECK(osmo_l23_call_dial_no_sim(defaults[i]) == 0);
		dispatch();
		CHECK(dials == 5 + (int)i && state() == L23_CALL_DIALING);
		CHECK(osmo_l23_call_status(&status) == 0 && !strcmp(status.number, defaults[i]));
		notify(MNCC_CALL_PROC_IND, 16 + i);
		notify(MNCC_REL_CNF, 16 + i);
	}
	phone.subscr.sim_valid = true;
	CHECK(osmo_l23_call_clear() == 0);
	dispatch();
	CHECK(state() == L23_CALL_NONE);
	data_call();
	expected_dial = "1002";
	CHECK(osmo_l23_call_dial("1002") == 0);
	dispatch();
	CHECK(state() == L23_CALL_DIALING);
	data_call();
	struct gsm_mncc speech = {.callref = 62, .fields = MNCC_F_BEARER_CAP};
	notify(MNCC_CALL_PROC_IND, 61);
	notify(MNCC_REL_CNF, 61);
	speech.bearer_cap.transfer = GSM48_BCAP_ITCAP_SPEECH;
	CHECK(phone.mncc_entity.mncc_recv(&phone, MNCC_SETUP_IND, &speech) == 0);
	CHECK(state() == L23_CALL_INCOMING);
	refused_card();
	close(wake->fd);
	return errors ? 1 : 0;
}
