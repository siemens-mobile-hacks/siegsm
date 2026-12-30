/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>
#include <poll.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/sim.h>
#include <osmocom/bb/common/subscriber.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/core/select.h>
#include <osmocom/core/timer.h>
#include <siegsm/l23/osmo_l23_call.h>
#include <siegsm/l23/osmo_l23_sim.h>
#include <siegsm/siegsm.h>

LLIST_HEAD(ms_list);
void siegsm_event_code_result(enum l23_sim_code code, enum siegsm_pin_result result, uint8_t tries) {
	(void)code;
	(void)result;
	(void)tries;
}
struct l23_fdn_change;
void l23_fdn_change_run(struct osmocom_ms *ms, struct l23_fdn_change *c) { (void)ms; (void)c; abort(); }

static struct osmocom_ms phone;
static int looks, looks_nobody, looks_stopped;
void l23_look_queued(void) {}
void l23_look_stop(void) { looks_stopped++; }
void l23_look_run(struct osmocom_ms *ms, bool all) {
	assert(all);
	looks += ms == &phone;
	looks_nobody += !ms;
}
static struct osmo_fd *wake;
static int removes, inserts;

void osmo_fd_setup(struct osmo_fd *fd, int n, unsigned int when,
        int (*cb)(struct osmo_fd *, unsigned int), void *data, unsigned int priv) {
	*fd = (struct osmo_fd){.fd = n, .when = when, .cb = cb, .data = data, .priv_nr = priv};
}

int osmo_fd_register(struct osmo_fd *fd) {
	wake = fd;
	return 0;
}

int gsm_subscr_remove(struct osmocom_ms *ms) {
	assert(ms == &phone && ms->subscr.sim_valid);
	removes++;
	return 0;
}

int gsm_subscr_insert(struct osmocom_ms *ms) {
	assert(ms == &phone && !ms->subscr.sim_valid);
	ms->subscr.sim_valid = true;
	inserts++;
	return 0;
}

static enum l23_call_state call;
int osmo_l23_call_status(struct l23_call *out) {
	*out = (struct l23_call){.state = call};
	return 0;
}

static bool card_read = true;
bool l23_files_card(void) { return card_read; }

static struct osmo_timer_list *waiting;
void osmo_timer_setup(struct osmo_timer_list *timer, void (*cb)(void *), void *data) {
	timer->cb = cb;
	timer->data = data;
}
void osmo_timer_schedule(struct osmo_timer_list *timer, int s, int us) {
	assert(s == 1 && !us);
	waiting = timer;
}

static int lost;
void osmo_l23_subscr_pin_lost(struct osmocom_ms *ms) {
	assert(ms == &phone);
	lost++;
}

static char given[2][9];
static int given_mode, pins;
int gsm_subscr_sim_pin(struct osmocom_ms *ms, const char *pin, const char *pin2, int8_t mode) {
	assert(ms == &phone);
	strcpy(given[0], pin);
	strcpy(given[1], pin2);
	given_mode = mode;
	pins++;
	return 0;
}

static void dispatch(void) {
	struct pollfd fd = {.fd = wake->fd, .events = POLLIN};
	assert(poll(&fd, 1, 0) == 1);
	assert(wake->cb(wake, OSMO_FD_READ) == 0);
}

static time_t seconds;
int clock_gettime(clockid_t id, struct timespec *now) {
	assert(id == CLOCK_MONOTONIC);
	*now = (struct timespec){.tv_sec = seconds};
	return 0;
}

void osmo_panic(const char *fmt, ...) {
	(void)fmt;
	abort();
}

static struct msgb request;
static struct {
	struct sim_hdr hdr;
	uint8_t bytes[L23_SIM_SMS_SIZE];
} reply;
static void (*complete)(struct osmocom_ms *, struct msgb *);
static unsigned jobs;

uint32_t sim_open(struct osmocom_ms *ms, void (*cb)(struct osmocom_ms *, struct msgb *)) {
	assert(ms == &phone && !complete);
	complete = cb;
	return 15;
}

void sim_close(struct osmocom_ms *ms, uint32_t handle) {
	assert(ms == &phone && handle == 15 && complete);
	complete = NULL;
}

struct msgb *gsm_sim_msgb_alloc(uint32_t handle, uint8_t type) {
	reply.hdr = (struct sim_hdr){.handle = handle, .job_type = type};
	request.data = (uint8_t *)&reply;
	request.len = sizeof(reply.hdr);
	request.head = request.data;
	request.tail = request.data + request.len;
	request.data_len = sizeof(reply);
	return &request;
}

void sim_job(struct osmocom_ms *ms, struct msgb *msg) {
	assert(ms == &phone && msg == &request);
	assert(reply.hdr.path[0] == 0x7f10 && !reply.hdr.path[1] && reply.hdr.file == 0x6f3c);
	assert(reply.hdr.rec_mode == 4);
	assert(reply.hdr.job_type == SIM_JOB_READ_RECORD || reply.hdr.job_type == SIM_JOB_UPDATE_RECORD);
	jobs++;
}

void msgb_free(struct msgb *msg) {
	assert(msg == &request);
}

static void pin_and_puk(void) {
	assert(osmo_l23_sim_unblock("1234567", "1234") == -EINVAL);
	assert(osmo_l23_sim_unblock("123456789", "1234") == -EINVAL);
	assert(osmo_l23_sim_unblock("1234567a", "1234") == -EINVAL);
	assert(osmo_l23_sim_unblock("12345678", "123") == -EINVAL);
	assert(osmo_l23_sim_unblock("12345678", "123456789") == -EINVAL);
	assert(osmo_l23_sim_unblock(NULL, "1234") == -EINVAL);
	assert(!osmo_l23_sim_unblock("12345678", "4321"));
	assert(osmo_l23_sim_unblock("12345678", "4321") == -EBUSY && osmo_l23_sim_pin("1234") == -EBUSY);
	dispatch();
	assert(pins == 1 && given_mode == 99);
	assert(!strcmp(given[0], "12345678") && !strcmp(given[1], "4321"));
	/* Once only: a later wake or PIN does not send the PUK again. */
	assert(!osmo_l23_sim_insert());
	dispatch();
	assert(pins == 1);
	assert(!osmo_l23_sim_pin("1234"));
	dispatch();
	assert(pins == 2 && !given_mode && !strcmp(given[0], "1234") && !given[1][0]);
	osmo_l23_sim_pin_lost();
	dispatch();
	assert(lost == 1 && pins == 2);
}

static void sim_sms(void) {
	uint32_t ticket, next;
	uint8_t data[L23_SIM_SMS_SIZE];
	assert(osmo_l23_sim_sms_start(0, &ticket) == -EINVAL);
	assert(osmo_l23_sim_sms_start(255, &ticket) == -EINVAL);
	assert(!osmo_l23_sim_sms_start(20, &ticket));
	assert(osmo_l23_sim_sms_start(1, &next) == -EBUSY);
	dispatch();
	assert(reply.hdr.rec_no == 20 && reply.hdr.job_type == SIM_JOB_READ_RECORD);
	assert(jobs == 1 && osmo_l23_sim_sms_poll(ticket, data, NULL) == -EAGAIN);
	assert(osmo_l23_sim_sms_start(1, &next) == -EBUSY);
	reply.hdr.job_type = SIM_JOB_OK;
	request.len += sizeof(data);
	unsigned count = 0;
	osmo_l23_sim_sms_size(15, 20 * sizeof(data), sizeof(data));
	osmo_l23_sim_sms_size(16, 10 * sizeof(data), sizeof(data));
	osmo_l23_sim_sms_size(15, 100, 0);
	osmo_l23_sim_sms_size(15, sizeof(data) + 1, sizeof(data));
	memset(reply.bytes, 0x42, sizeof(data));
	complete(&phone, &request);
	assert(!osmo_l23_sim_sms_poll(ticket, data, &count));
	assert(count == 20 && !memcmp(data, reply.bytes, sizeof(data)));
	assert(osmo_l23_sim_sms_poll(ticket, data, NULL) == -ECANCELED);
	assert(!osmo_l23_sim_sms_start(20, &next));
	dispatch();
	reply.hdr.job_type = SIM_JOB_OK;
	request.len += sizeof(data) - 1;
	complete(&phone, &request);
	assert(osmo_l23_sim_sms_poll(next, data, NULL) == -EIO);
	assert(!osmo_l23_sim_sms_start(20, &next));
	dispatch();
	seconds += 5;
	assert(osmo_l23_sim_sms_poll(next, data, NULL) == -ETIMEDOUT);
	assert(!osmo_l23_sim_sms_start(20, &ticket));
	complete(&phone, &request);
	assert(osmo_l23_sim_sms_poll(ticket, data, NULL) == -EAGAIN);
	dispatch();
	complete(&phone, &request);
	assert(osmo_l23_sim_sms_poll(ticket, data, NULL) == -EIO);
	assert(osmo_l23_sim_sms_poll(next, data, NULL) == -ECANCELED);
	assert(!osmo_l23_sim_sms_start(20, &ticket));
	dispatch();
	osmo_l23_sim_suspend();
	dispatch();
	reply.hdr.job_type = SIM_JOB_OK;
	request.len += sizeof(data);
	complete(&phone, &request);
	assert(osmo_l23_sim_sms_poll(ticket, data, NULL) == -ECANCELED);
	osmo_l23_sim_resume();
	dispatch();
}

static void card_reply(unsigned slot, uint8_t status, unsigned count) {
	assert(reply.hdr.job_type == SIM_JOB_READ_RECORD && reply.hdr.rec_no == slot);
	osmo_l23_sim_sms_size(15, count * L23_SIM_SMS_SIZE, L23_SIM_SMS_SIZE);
	memset(reply.bytes, 0xff, sizeof(reply.bytes));
	reply.bytes[0] = status;
	reply.hdr.job_type = SIM_JOB_OK;
	request.len += sizeof(reply.bytes);
	complete(&phone, &request);
}

static void updated(unsigned slot) {
	assert(reply.hdr.job_type == SIM_JOB_UPDATE_RECORD && reply.hdr.rec_no == slot);
	assert(request.len == sizeof(reply.hdr) + L23_SIM_SMS_SIZE);
	assert(osmo_l23_sim_sms_updating(15, slot) && !osmo_l23_sim_sms_updating(15, 1));
	reply.hdr.job_type = SIM_JOB_OK;
	request.len = sizeof(reply.hdr);
	complete(&phone, &request);
}

static void copy_sms(void) {
	uint8_t text[L23_SIM_SMS_SIZE];
	memset(text, 0xff, sizeof(text));
	uint32_t ticket;
	assert(osmo_l23_sim_sms_append(text, 1, &ticket) == -EINVAL);
	text[0] = 3;
	for (int i = 0; i < 4; i++) {
		uint8_t *copy = malloc(sizeof(text));
		assert(copy);
		memcpy(copy, text, sizeof(text));
		assert(!osmo_l23_sim_sms_append(copy, 1, &ticket));
		dispatch();
		card_reply(1, 1, 2);
		assert(osmo_l23_sim_sms_result(ticket) == -EAGAIN);
		card_reply(2, i == 0 ? 7 : 0, 2);
		if (!i) {
			assert(osmo_l23_sim_sms_result(ticket) == -ENOSPC);
			continue;
		}
		assert(!memcmp(reply.bytes, text, sizeof(text)));
		if (i == 3) {
			osmo_l23_sim_suspend();
			assert(!osmo_l23_sim_sms_updating(15, 2));
			complete(&phone, &request);
			assert(osmo_l23_sim_sms_result(ticket) == -ECANCELED);
			dispatch();
			osmo_l23_sim_resume();
			dispatch();
			continue;
		}
		updated(2);
		assert(osmo_l23_sim_sms_result(ticket) == -EAGAIN);
		card_reply(2, i == 1 ? 1 : 3, 2);
		assert(osmo_l23_sim_sms_result(ticket) == (i == 1 ? -EIO : 2));
	}
}

static void multipart_sms(void) {
	uint32_t ticket;
	for (int i = 0; i < 5; i++) {
		uint8_t *data = malloc(2 * L23_SIM_SMS_SIZE);
		assert(data);
		memset(data, 0xff, 2 * L23_SIM_SMS_SIZE);
		data[0] = 3;
		assert(osmo_l23_sim_sms_append(data, 2, &ticket) == -EINVAL);
		data[L23_SIM_SMS_SIZE] = 1;
		assert(!osmo_l23_sim_sms_append(data, 2, &ticket));
		dispatch();
		card_reply(1, 5, 4);
		card_reply(2, 0, 4);
		card_reply(3, 7, 4);
		card_reply(4, i == 0 ? 1 : 0, 4);
		if (!i) {
			assert(osmo_l23_sim_sms_result(ticket) == -ENOSPC);
			continue;
		}
		card_reply(2, i == 1 ? 1 : 0, 4);
		if (i == 1) {
			assert(osmo_l23_sim_sms_result(ticket) == -ESTALE);
			continue;
		}
		assert(reply.bytes[0] == 3);
		updated(2);
		card_reply(2, 3, 4);
		assert(osmo_l23_sim_sms_result(ticket) == -EAGAIN);
		card_reply(4, i == 2 ? 1 : 0, 4);
		if (i == 2) {
			assert(osmo_l23_sim_sms_result(ticket) == -ESTALE);
			continue;
		}
		assert(reply.bytes[0] == 1);
		updated(4);
		card_reply(4, i == 3 ? 3 : 1, 4);
		assert(osmo_l23_sim_sms_result(ticket) == (i == 3 ? -EIO : 2));
	}
}

static void second_passes(void) {
	struct osmo_timer_list *timer = waiting;

	assert(timer);
	waiting = NULL;
	timer->cb(timer->data);
	dispatch();
}

/* The card is taken out and put in again, without a word about its PIN. */
static void refresh(void) {
	int out = removes, in = inserts, codes = pins;

	assert(!osmo_l23_sim_refresh());
	dispatch();
	assert(removes == out + 1 && inserts == in && !waiting);
	/* Once more while the network is told. */
	assert(!osmo_l23_sim_refresh());
	dispatch();
	assert(removes == out + 1 && inserts == in && !waiting);
	phone.subscr.sim_valid = false;
	osmo_l23_sim_detached();
	dispatch();
	assert(removes == out + 1 && inserts == in + 1);

	/* It waits for the files that are being read, and for a call begun meanwhile. */
	card_read = false;
	assert(!osmo_l23_sim_refresh());
	dispatch();
	second_passes();
	assert(removes == out + 1 && waiting);
	card_read = true;
	call = L23_CALL_DIALING;
	assert(osmo_l23_sim_refresh() == -EBUSY);
	second_passes();
	assert(removes == out + 1 && waiting);
	call = L23_CALL_ENDED;
	second_passes();
	assert(removes == out + 2 && !waiting);
	phone.subscr.sim_valid = false;
	osmo_l23_sim_detached();
	dispatch();
	assert(inserts == in + 2);

	/* A card that the network had refused. */
	phone.subscr.sim_valid = false;
	assert(!osmo_l23_sim_refresh());
	dispatch();
	assert(removes == out + 2 && inserts == in + 3 && !waiting);

	/* GSM off meanwhile: the card is read when it comes on again anyway. */
	osmo_l23_sim_suspend();
	dispatch();
	phone.subscr.sim_valid = false;
	osmo_l23_sim_detached();
	assert(!osmo_l23_sim_refresh());
	dispatch();
	assert(inserts == in + 3);
	osmo_l23_sim_resume();
	dispatch();
	assert(removes == out + 3 && inserts == in + 4 && !waiting && pins == codes);
}

/* An ATR can find a working SIM before GSM is switched back on. */
static void insert_while_suspended(void) {
	int in = inserts;
	phone.subscr.sim_valid = phone.subscr.imsi_attached = false;
	osmo_l23_sim_suspend();
	dispatch();
	assert(!osmo_l23_sim_detaching());
	assert(!osmo_l23_sim_insert());
	dispatch();
	assert(inserts == in);
	osmo_l23_sim_resume();
	dispatch();
	assert(inserts == in + 1 && phone.subscr.sim_valid);

	phone.subscr.sim_valid = false;
	assert(!osmo_l23_sim_look(true));
	dispatch();
	assert(inserts == in + 1);
}

int main(void) {
	osmo_l23_sim_init();
	uint32_t ticket;
	uint8_t data[L23_SIM_SMS_SIZE];
	assert(!osmo_l23_sim_sms_start(1, &ticket));
	dispatch();
	assert(osmo_l23_sim_sms_poll(ticket, data, NULL) == -ENODEV);
	osmo_l23_sim_suspend();
	dispatch();
	assert(!osmo_l23_sim_detaching());
	osmo_l23_sim_resume();
	dispatch();
	assert(!osmo_l23_sim_look(true));
	dispatch();
	assert(looks_nobody == 1);
	int stopped = looks_stopped;
	osmo_l23_sim_suspend();
	dispatch();
	assert(looks_stopped == stopped + 1);
	osmo_l23_sim_resume();
	dispatch();
	llist_add(&phone.entity, &ms_list);
	assert(!osmo_l23_sim_look(true));
	dispatch();
	call = L23_CALL_ACTIVE;
	assert(osmo_l23_sim_look(true) == -EBUSY);
	call = L23_CALL_NONE;
	assert(looks == 1);
	phone.started = phone.subscr.sim_valid = true;
	sim_sms();
	copy_sms();
	multipart_sms();
	osmo_l23_sim_suspend();
	dispatch();
	assert(!osmo_l23_sim_detaching() && !removes);
	osmo_l23_sim_resume();
	dispatch();
	phone.subscr.imsi_attached = true;
	osmo_l23_sim_suspend();
	dispatch();
	assert(osmo_l23_sim_detaching() && removes == 1);
	phone.subscr.sim_valid = false;
	osmo_l23_sim_detached();
	assert(!osmo_l23_sim_detaching() && !inserts);
	osmo_l23_sim_resume();
	dispatch();
	assert(inserts == 1);
	osmo_l23_sim_suspend();
	dispatch();
	osmo_l23_sim_resume();
	dispatch();
	assert(removes == 2 && inserts == 1);
	phone.subscr.sim_valid = false;
	osmo_l23_sim_detached();
	dispatch();
	assert(inserts == 2);
	refresh();
	pin_and_puk();
	insert_while_suspended();
	return 0;
}
