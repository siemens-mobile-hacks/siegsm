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
#include <osmocom/bb/mobile/mncc.h>
#include <osmocom/bb/mobile/mncc_ms.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/select.h>
#include <osmocom/gsm/protocol/gsm_04_08.h>

#include "osmo_l23_call.h"

LLIST_HEAD(ms_list);
static struct osmocom_ms phone;
static struct osmo_fd *wake;
static int errors, answers, hangups, rejects, notifications;
static const char *expected_dial = "1002";
static int dials, holds, retrieves, disconnects;
static unsigned last_ref;
static char digits[32];

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "line %d: %s\n", __LINE__, #expr); errors++; \
} } while (0)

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

int mncc_hangup(struct osmocom_ms *ms) {
	hangups++;
	return 0;
}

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
	if (type == MNCC_HOLD_REQ || type == MNCC_RETRIEVE_REQ || type == MNCC_DISC_REQ) {
		CHECK(m->callref == 7 || m->callref == 8);
		if (type == MNCC_HOLD_REQ)
			holds++;
		else if (type == MNCC_RETRIEVE_REQ)
			retrieves++;
		else {
			CHECK(m->cause.value == GSM48_CC_CAUSE_NORM_CALL_CLEAR);
			disconnects++;
		}
		return 0;
	}
	CHECK(type == MNCC_REL_REQ && m->cause.value == GSM48_CC_CAUSE_USER_BUSY);
	rejects++;
	return 0;
}

static int receive(struct osmocom_ms *ms, int type, void *arg) {
	notifications++;
	return 0;
}

static void notify(int kind, unsigned ref) {
	struct gsm_mncc m = {.callref = ref};
	strcpy(m.calling.number, ref == 8 ? "1008" : "1001");
	int before = notifications;
	CHECK(phone.mncc_entity.mncc_recv(&phone, kind, &m) == 0);
	CHECK(notifications == before + 1);
}

static int state(void) {
	struct l23_call c;
	CHECK(osmo_l23_call_status(&c) == 0);
	return c.state;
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
	CHECK(last_ref == 8 && rejects == 1);
	notify(MNCC_REL_CNF, 8);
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

int main(void) {
	struct l23_call status;
	CHECK(osmo_l23_call_answer() == -ENOTCONN);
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
	CHECK(state() == L23_CALL_ACTIVE);
	notify(MNCC_HOLD_CNF, 7);
	CHECK(osmo_l23_call_hangup() == 0);
	dispatch();
	CHECK(disconnects == 1 && hangups == 0);
	notify(MNCC_REL_IND, 7);
	CHECK(state() == L23_CALL_ENDED);
	CHECK(osmo_l23_call_clear() == 0);
	dispatch();
	notify(MNCC_SETUP_IND, 9);
	CHECK(osmo_l23_call_reject() == 0);
	dispatch();
	CHECK(rejects == 2 && state() == L23_CALL_NONE);
	notify(MNCC_REL_CNF, 9);
	CHECK(state() == L23_CALL_NONE);

	CHECK(osmo_l23_call_dial("1002") == 0);
	dispatch();
	CHECK(state() == L23_CALL_DIALING);
	CHECK(dials == 1);
	CHECK(osmo_l23_call_dial("1002") == -EBUSY);
	notify(MNCC_CALL_PROC_IND, 10);
	notify(MNCC_REL_CNF, 9);
	CHECK(state() == L23_CALL_DIALING);
	notify(MNCC_ALERT_IND, 10);
	CHECK(state() == L23_CALL_ALERTING);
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
	CHECK(hangups == 1);
	CHECK(osmo_l23_call_dtmf("#") == 0);
	notify(MNCC_REL_CNF, 10);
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
	CHECK(!osmo_l23_call_emergency("+112") && !osmo_l23_call_emergency("1120"));
	CHECK(!osmo_l23_call_emergency("*112#") && !osmo_l23_call_emergency("911 "));
	CHECK(osmo_l23_call_dial("emerg") == -EINVAL);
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
	close(wake->fd);
	return errors ? 1 : 0;
}
