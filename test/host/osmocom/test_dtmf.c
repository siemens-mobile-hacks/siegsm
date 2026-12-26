/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <osmocom/core/logging.h>
#undef LOGP
#define LOGP(...) ((void)0)
#include <osmocom/core/timer.h>
static void test_schedule(struct osmo_timer_list *, int, int);
#define osmo_timer_schedule test_schedule
#include "mnccms.c"
#undef osmo_timer_schedule

static int starts, stops, delay;
static struct gsm_call current;

void l23_vty_ms_notify(struct osmocom_ms *ms, const char *fmt, ...) {
	assert(0);
}

int mncc_tx_to_cc(void *ms, int type, void *data) {
	struct gsm_mncc *m = data;
	assert(m->callref == current.callref);
	if (type == MNCC_START_DTMF_REQ) {
		assert(starts < 6 && m->keypad == "12#567"[starts]);
		starts++;
	} else {
		assert(type == MNCC_STOP_DTMF_REQ);
		stops++;
	}
	return 0;
}

static void test_schedule(struct osmo_timer_list *t, int sec, int usec) {
	assert(t == &current.dtmf_timer);
	assert(!delay || delay == 10000000); /* the answer came before the limit */
	delay = sec * 1000000 + usec;
}

static void tick(int ms) {
	assert(delay == ms * 1000);
	delay = 0;
	current.dtmf_timer.cb(current.dtmf_timer.data);
}

static void response(int type) {
	struct gsm_mncc msg = {.msg_type = type, .callref = current.callref};
	dtmf_statemachine(&current, &msg);
}

int main(void) {
	current.callref = 17;
	llist_add(&current.entry, &call_list);
	assert(mncc_dtmf(NULL, "1") == 0);
	assert(mncc_dtmf(NULL, "2") == 0);
	assert(starts == 1);
	response(MNCC_START_DTMF_REJ);
	tick(120);
	assert(starts == 2 && stops == 0);
	response(MNCC_START_DTMF_RSP);
	tick(70);
	assert(stops == 1);
	assert(mncc_dtmf(NULL, "#") == 0);
	response(MNCC_STOP_DTMF_RSP);
	tick(120);
	assert(starts == 3);
	response(MNCC_START_DTMF_REJ);
	assert(current.dtmf_state == DTMF_ST_IDLE && !osmo_timer_pending(&current.dtmf_timer));
	delay = 0;

	/* No answer to START, or to STOP: the waiting keys are dropped and new ones taken. */
	assert(mncc_dtmf(NULL, "59") == 0);
	tick(10000);
	assert(starts == 4 && current.dtmf_state == DTMF_ST_IDLE && !delay);
	response(MNCC_START_DTMF_RSP); /* too late */
	assert(starts == 4 && !delay);
	assert(mncc_dtmf(NULL, "69") == 0);
	response(MNCC_START_DTMF_RSP);
	tick(70);
	assert(starts == 5 && stops == 2);
	tick(10000);
	assert(current.dtmf_state == DTMF_ST_IDLE && !delay);
	assert(mncc_dtmf(NULL, "7") == 0 && starts == 6);
	return 0;
}
