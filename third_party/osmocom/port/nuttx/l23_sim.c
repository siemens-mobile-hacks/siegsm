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
#include <unistd.h>

#include <osmocom/bb/common/ms.h>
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
