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
#include <osmocom/bb/mobile/gsm411_sms.h>
#include <osmocom/core/select.h>
#include <osmocom/core/timer.h>
#include <siegsm/sms.h>
#include <siegsm/l23/osmo_l23_sms.h>

/* Fixed dialling's answer. */
static int fdn;
int osmo_l23_fdn_check(const char *number) { (void)number; return fdn; }
void l23_sms_reference_used(uint8_t reference) { (void)reference; }
bool l23_sim_service(unsigned service) { (void)service; return false; }
enum siegsm_sms_coding siegsm_sms_coding(uint8_t dcs) { (void)dcs; abort(); }
int toolkit_download(const uint8_t *sca, size_t sca_len, const uint8_t *tpdu, size_t bytes) {
	(void)sca; (void)sca_len; (void)tpdu; (void)bytes;
	abort();
}
int osmo_l23_sms_answer(struct gsm_trans *trans, uint8_t ref, uint8_t cause, const uint8_t *report,
        size_t n) {
	(void)trans; (void)ref; (void)cause; (void)report; (void)n;
	abort();
}

LLIST_HEAD(ms_list);
static struct osmocom_ms phone;
static struct osmo_fd *wake;
static int errors, submissions, notices, result;
static bool enabled = true;
static struct gsm_sms sms, memory;
static int wait_s;
static struct osmo_timer_list *timer;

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

void osmo_timer_setup(struct osmo_timer_list *t, void (*cb)(void *), void *data) {
	t->cb = cb;
	t->data = data;
}

void osmo_timer_schedule(struct osmo_timer_list *t, int sec, int usec) {
	CHECK(!timer && (sec == 0) == (usec > 0));
	timer = t;
	wait_s = sec;
}

static void tick(void) {
	struct osmo_timer_list *t = timer;
	timer = NULL;
	CHECK(t != NULL);
	if (t)
		t->cb(t->data);
}

struct gsm_sms *sms_alloc(void) {
	return notices < 0 ? &memory : &sms;
}

int gsm411_tx_sms_submit(struct osmocom_ms *ms, const char *sca, struct gsm_sms *msg) {
	if (!sca) {
		CHECK(ms == &phone && msg == &memory);
		notices = -notices;
		return 0;
	}
	CHECK(ms == &phone && msg == &sms && !strcmp(sca, "+1234"));
	submissions++;
	return 0;
}

static bool allowed(void) {
	return enabled;
}

static void done(uint32_t id, int rc) {
	CHECK(id == 1);
	result = rc;
}

int main(void) {
	struct siegsm_sms_data part = {.udhi = true, .reference = 255, .request_report = 1, .udl = 10, .data = {6, 8, 4, 0, 1, 2, 1}};
	llist_add(&phone.entity, &ms_list);
	strcpy(phone.subscr.sms_sca, "+1234");
	osmo_l23_sms_callbacks(NULL, done, allowed);
	osmo_l23_sms_init();
	phone.mmlayer.state = GSM48_MM_ST_MM_IDLE;
	fdn = -EACCES;
	CHECK(osmo_l23_sms_send(1, "1002", &part) == -EACCES);
	fdn = 0;
	CHECK(osmo_l23_sms_send(1, "1002", &part) == 0);
	dispatch();
	CHECK(submissions == 1 && sms.ud_hdr_ind);
	uint8_t first = sms.msg_ref;
	CHECK(first == 255 && sms.status_rep_req);
	osmo_l23_sms_report(&sms, 0);

	phone.mmlayer.state = GSM48_MM_ST_WAIT_NETWORK_CMD;
	part.data[6]++;
	part.reference++;
	CHECK(osmo_l23_sms_send(1, "1002", &part) == 0);
	dispatch();
	tick();
	CHECK(submissions == 1 && timer);
	CHECK(osmo_l23_sms_send(1, "1002", &part) == -EBUSY);
	phone.mmlayer.state = GSM48_MM_ST_MM_IDLE;
	tick();
	CHECK(submissions == 2 && sms.msg_ref != first && !timer);
	osmo_l23_sms_report(&sms, 21);
	CHECK(result == 21 && !timer);

	phone.mmlayer.state = GSM48_MM_ST_WAIT_NETWORK_CMD;
	CHECK(osmo_l23_sms_send(1, "1002", &part) == 0);
	dispatch();
	enabled = false;
	tick();
	CHECK(result == -EPERM && !timer);
	enabled = true;
	CHECK(osmo_l23_sms_send(1, "1002", &part) == 0);
	dispatch();
	for (int i = 0; timer && i < 150; i++)
		tick();
	CHECK(result == -ETIMEDOUT && !timer && submissions == 2);

	/* RP-SMMA: a send waits for its answer, a failure is repeated once after 30 s. */
	phone.mmlayer.state = GSM48_MM_ST_MM_IDLE;
	notices = -1;
	CHECK(osmo_l23_sms_memory_available() == 0);
	dispatch();
	CHECK(notices == 1 && submissions == 2);
	CHECK(osmo_l23_sms_send(1, "1002", &part) == 0);
	dispatch();
	CHECK(submissions == 2);
	osmo_l23_sms_report(&memory, 41);
	CHECK(timer && wait_s == 30);
	struct osmo_timer_list *retry = timer;
	timer = NULL;
	dispatch();
	CHECK(submissions == 3);
	notices = -2;
	retry->cb(retry->data);
	dispatch();
	CHECK(notices == -2); /* the send is under way */
	osmo_l23_sms_report(&sms, 0);
	CHECK(result == 0);
	dispatch();
	CHECK(notices == 2);
	osmo_l23_sms_report(&memory, 41);
	CHECK(!timer);
	dispatch();
	CHECK(notices == 2 && submissions == 3);
	close(wake->fd);
	return errors ? 1 : 0;
}
