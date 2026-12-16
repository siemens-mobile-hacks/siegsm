/* SPDX-License-Identifier: MIT */
/*
 * The SIM's PIN from the user to layer23 (api/osmo_l23_sim.h). gsm_subscr_sim_pin() queues a
 * SIM job, so it must run in layer23's own thread: the PIN waits in a buffer and an eventfd
 * wakes the select loop (osmo_l23_sim_init registers it from that thread), like the L1CTL
 * transport's own eventfd.
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/sim.h>
#include <osmocom/bb/common/subscriber.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/select.h>

#include "osmo_l23_sim.h"

#define PIN_MAX 8

static int wake_fd = -1;
static struct osmo_fd wake_oftd;
static pthread_mutex_t pin_mutex = PTHREAD_MUTEX_INITIALIZER;
static char pin_pending[PIN_MAX + 1];
static bool insert_pending;
static bool suspended, detaching;
static bool removed; /* layer23 thread only */

/* Only the select loop owns SIM handles. pin_mutex protects the mailbox.
 * One active job at a time, including while the caller stops polling. */
static struct {
	uint32_t ticket, handle;
	unsigned pending, count;
	struct timespec deadline;
	int result;
	uint8_t data[L23_SIM_SMS_SIZE];
} sms;

/* Release only the mailbox. The select loop owns the old job until
 * reply or teardown, so a delayed callback still closes its own handle. */
static void sms_cancel(int error) {
	sms.pending = 0;
	sms.handle = 0;
	sms.result = error;
	memset(sms.data, 0, sizeof(sms.data));
}

static void sms_expire(struct timespec now) {
	if (sms.ticket && (sms.result == -EAGAIN || !sms.result) &&
	        (now.tv_sec > sms.deadline.tv_sec || (now.tv_sec == sms.deadline.tv_sec &&
	        now.tv_nsec >= sms.deadline.tv_nsec)))
		sms_cancel(-ETIMEDOUT);
}

int osmo_l23_sim_sms_start(unsigned record, uint32_t *ticket) {
	if (!ticket || !record || record > 254)
		return -EINVAL;
	pthread_mutex_lock(&pin_mutex);
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	sms_expire(now);
	int rc = 0;
	if (wake_fd < 0 || suspended)
		rc = -ENOTCONN;
	else if (sms.pending || sms.handle)
		rc = -EBUSY;
	else if (eventfd_write(wake_fd, 1))
		rc = -EIO;
	else {
		if (!++sms.ticket)
			sms.ticket++;
		*ticket = sms.ticket;
		sms.pending = record;
		sms.count = 0;
		sms.deadline = now;
		sms.deadline.tv_sec += 5;
		sms.result = -EAGAIN;
		memset(sms.data, 0, sizeof(sms.data));
	}
	pthread_mutex_unlock(&pin_mutex);
	return rc;
}

void osmo_l23_sim_sms_size(uint32_t handle, unsigned bytes, unsigned stride) {
	if (stride != L23_SIM_SMS_SIZE || bytes % stride || bytes / stride > 254)
		return;
	pthread_mutex_lock(&pin_mutex);
	if (handle && sms.handle == handle)
		sms.count = bytes / stride;
	pthread_mutex_unlock(&pin_mutex);
}

int osmo_l23_sim_sms_poll(uint32_t ticket, uint8_t record[L23_SIM_SMS_SIZE], unsigned *count) {
	if (!ticket || !record)
		return -EINVAL;
	pthread_mutex_lock(&pin_mutex);
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	sms_expire(now);
	int rc = ticket == sms.ticket ? sms.result : -ECANCELED;
	if (!rc) {
		if (count)
			*count = sms.count;
		memcpy(record, sms.data, sizeof(sms.data));
		memset(sms.data, 0, sizeof(sms.data));
		sms.result = -ECANCELED;
	}
	pthread_mutex_unlock(&pin_mutex);
	return rc;
}

static void sms_reply(struct osmocom_ms *ms, struct msgb *msg) {
	struct sim_hdr *sh = (struct sim_hdr *)msg->data;
	sim_close(ms, sh->handle);
	pthread_mutex_lock(&pin_mutex);
	if (sms.handle == (uint32_t)sh->handle) {
		sms.handle = 0;
		if (sms.result == -EAGAIN) {
			sms.result = -EIO;
			if (ms->subscr.sim_valid && sh->job_type == SIM_JOB_OK &&
			        msg->len == sizeof(*sh) + sizeof(sms.data)) {
				memcpy(sms.data, sh + 1, sizeof(sms.data));
				sms.result = 0;
			}
		}
	}
	pthread_mutex_unlock(&pin_mutex);
	msgb_free(msg);
}

/* Called under pin_mutex by the select loop. */
static void sms_dispatch(struct osmocom_ms *ms) {
	if (!sms.pending)
		return;
	unsigned record = sms.pending;
	sms.pending = 0;
	if (!ms || !ms->started || !ms->subscr.sim_valid || suspended) {
		sms.result = -ENODEV;
		return;
	}
	uint32_t handle = sim_open(ms, sms_reply);
	struct msgb *msg = handle ? gsm_sim_msgb_alloc(handle, SIM_JOB_READ_RECORD) : NULL;
	if (!msg) {
		if (handle)
			sim_close(ms, handle);
		sms.result = -ENOMEM;
		return;
	}
	struct sim_hdr *sh = (struct sim_hdr *)msg->data;
	sh->path[0] = 0x7f10; /* DF TELECOM */
	sh->path[1] = 0;
	sh->file = 0x6f3c;
	sh->rec_no = record;
	sh->rec_mode = 4; /* absolute */
	sms.handle = handle;
	sim_job(ms, msg);
}

void osmo_l23_sim_detached(void) {
	pthread_mutex_lock(&pin_mutex);
	detaching = false;
	/* A slow network may release RR after the user already turned GSM
	 * back on. Reinsert on the next select turn, outside MM's handler. */
	if (!suspended && removed)
		(void)eventfd_write(wake_fd, 1);
	pthread_mutex_unlock(&pin_mutex);
}

static void set_suspended(bool off) {
	pthread_mutex_lock(&pin_mutex);
	if (wake_fd >= 0 && suspended != off) {
		suspended = off;
		if (off)
			sms_cancel(-ECANCELED);
		detaching = off;
		if (eventfd_write(wake_fd, 1) != 0)
			detaching = false;
	}
	pthread_mutex_unlock(&pin_mutex);
}

void osmo_l23_sim_suspend(void) {
	set_suspended(true);
}

int osmo_l23_sim_detaching(void) {
	pthread_mutex_lock(&pin_mutex);
	bool busy = detaching;
	pthread_mutex_unlock(&pin_mutex);
	return busy;
}

void osmo_l23_sim_resume(void) {
	set_suspended(false);
}

static int wake_read(struct osmo_fd *ofd, unsigned int what) {
	eventfd_t count;
	char pin[sizeof(pin_pending)];
	struct osmocom_ms *ms;

	(void)what;
	bool insert;

	if (eventfd_read(ofd->fd, &count) != 0)
		return 0;
	pthread_mutex_lock(&pin_mutex);
	memcpy(pin, pin_pending, sizeof(pin));
	pin_pending[0] = '\0';
	bool off = suspended;
	insert = insert_pending;
	insert_pending = false;
	sms_dispatch(llist_empty(&ms_list) ? NULL :
	        llist_first_entry(&ms_list, struct osmocom_ms, entity));
	pthread_mutex_unlock(&pin_mutex);
	if (llist_empty(&ms_list)) {
		pthread_mutex_lock(&pin_mutex);
		detaching = false;
		pthread_mutex_unlock(&pin_mutex);
		return 0;
	}
	ms = llist_first_entry(&ms_list, struct osmocom_ms, entity);
	if (off) {
		if (!removed && ms->started && ms->subscr.sim_valid && ms->subscr.imsi_attached)
			removed = gsm_subscr_remove(ms) == 0;
		if (!removed || !ms->subscr.sim_valid)
			osmo_l23_sim_detached();
		return 0;
	}
	if (removed && !ms->subscr.sim_valid) {
		removed = false;
		insert = true;
	}
	/* What the mobile app's VTY command "sim reader" does on a running phone. */
	if (insert && !ms->subscr.sim_valid && ms->started)
		gsm_subscr_insert(ms);
	if (pin[0])
		gsm_subscr_sim_pin(ms, pin, "", 0);
	return 0;
}

void osmo_l23_sim_init(void) {
	int fd;

	if (wake_fd >= 0)
		return;
	fd = eventfd(0, EFD_NONBLOCK);
	if (fd < 0)
		return;
	osmo_fd_setup(&wake_oftd, fd, OSMO_FD_READ, wake_read, NULL, 0);
	if (osmo_fd_register(&wake_oftd) != 0) {
		close(fd);
		wake_oftd.fd = -1;
		return;
	}
	wake_fd = fd;
}

int osmo_l23_sim_pin(const char *pin) {
	size_t n = strlen(pin);
	int ret = 0;

	if (wake_fd < 0)
		return -ENOTCONN;
	if (n < 4 || n > PIN_MAX || strspn(pin, "0123456789") != n)
		return -EINVAL;
	pthread_mutex_lock(&pin_mutex);
	if (pin_pending[0]) {
		ret = -EBUSY;
	} else {
		memcpy(pin_pending, pin, n + 1);
		ret = eventfd_write(wake_fd, 1) == 0 ? 0 : -EIO;
		if (ret != 0)
			pin_pending[0] = '\0';
	}
	pthread_mutex_unlock(&pin_mutex);
	return ret;
}

int osmo_l23_sim_insert(void) {
	int ret;

	if (wake_fd < 0)
		return -ENOTCONN;
	pthread_mutex_lock(&pin_mutex);
	insert_pending = true;
	ret = eventfd_write(wake_fd, 1) == 0 ? 0 : -EIO;
	pthread_mutex_unlock(&pin_mutex);
	return ret;
}
