/* SPDX-License-Identifier: MIT */
/* Queue phone commands onto the layer23 loop, which owns all SS transactions. */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/select.h>
#include <osmocom/core/timer.h>
#include <siegsm/ussd.h>
#include <siegsm/l23/l23_ussd_hooks.h>
#include <siegsm/l23/osmo_l23_fdn.h>
#include <siegsm/l23/osmo_l23_ussd.h>

enum command { NONE, START, REPLY, CANCEL };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct osmo_fd wake;
static int wake_fd = -1;
static uint32_t pending;
static enum command queued;
static bool can_reply;
static char code[L23_USSD_CODE];
static l23_ussd_result_fn result_fn;

/* Layer23 thread only. Keep the final result until SS releases the transaction.
 * A FACILITY with an invoke can instead prompt for a reply on the same SS. */
static struct osmo_timer_list timer;
static struct gsm_trans *active;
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
	if (more) {
		osmo_timer_schedule(&timer, 120, 0);
	} else {
		osmo_timer_del(&timer);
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
		report(status, false);
	}
}

bool l23_ussd_received(struct gsm_trans *trans, uint8_t dcs, const uint8_t *data,
        size_t bytes, bool prompt) {
	if (trans != active)
		return false;
	status = siegsm_ussd_decode(dcs, data, bytes, text);
	if (!status && prompt) {
		status = -ECONNRESET;
		report(0, true);
	}
	return true;
}

static void stop(int rc) {
	struct gsm_trans *trans = active;
	active = NULL;
	if (trans)
		l23_ussd_continue(trans, NULL);
	report(rc, false);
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
	osmo_timer_schedule(&timer, 30, 0);
	int rc;
	if (cmd == START) {
		struct osmocom_ms *ms = llist_first_entry(&ms_list, struct osmocom_ms, entity);
		rc = l23_ussd_begin(ms, request, &active);
	} else {
		rc = l23_ussd_continue(active, request);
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
	if (cmd != CANCEL) {
		if (!str || !*str || strlen(str) >= sizeof(code) || strspn(str, "0123456789*#") != strlen(str))
			return -EINVAL;
		if (cmd == START && ((*str != '*' && *str != '#') || str[strlen(str) - 1] != '#'))
			return -EINVAL;
	}
	/* An answer in a session isn't checked (EL71 A09C8E3E). */
	int rc = cmd == START ? osmo_l23_fdn_check(str) : 0;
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
		if (str)
			strcpy(code, str);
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
