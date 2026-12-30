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
#include <stdlib.h>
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
#include <osmocom/core/timer.h>

#include <siegsm/l23/osmo_l23_call.h>
#include <siegsm/l23/osmo_l23_sim.h>

#include "../../../../src/events.h"
#include "l23_files.h"

#define PIN_MAX 8
#define PUK_LEN 8

static int wake_fd = -1;
static struct osmo_fd wake_oftd;
static pthread_mutex_t pin_mutex = PTHREAD_MUTEX_INITIALIZER;
static char pin_pending[PIN_MAX + 1];
static char puk_pending[PUK_LEN + 1]; /* with it pin_pending is the new PIN */
static struct sim_code {
	bool due;
	enum l23_sim_code code;
	char now[PIN_MAX + 1], next[PIN_MAX + 1];
} code_pending;
static struct l23_fdn_change *change_pending;
static bool insert_pending;
static bool look_pending, look_all;
static bool pin_lost;
static bool suspended, detaching;
static bool refresh_due;
static bool removed; /* layer23 thread only */
static struct osmo_timer_list refresh_timer; /* while refresh_due has to wait */

/* Only the select loop owns SIM handles. pin_mutex protects the mailbox.
 * One active job at a time, including while the caller stops polling. */
static struct {
	uint32_t ticket, handle;
	unsigned pending, count, index, capacity;
	enum { SMS_READ, SMS_FIND, SMS_RECHECK, SMS_WRITE, SMS_VERIFY } phase;
	struct timespec deadline;
	int result;
	uint8_t data[L23_SIM_SMS_SIZE];
	uint8_t *copy, slots[254];
	unsigned parts, found, part;
} sms;

/* Release only the mailbox. The select loop owns the old job until
 * reply or teardown, so a delayed callback still closes its own handle. */
static void sms_cancel(int error) {
	free(sms.copy);
	sms.copy = NULL;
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

static int sms_start(unsigned record, uint8_t *copy, unsigned parts, uint32_t *ticket) {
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
		sms.capacity = 0;
		sms.phase = copy ? SMS_FIND : SMS_READ;
		sms.deadline = now;
		sms.deadline.tv_sec += 5;
		sms.result = -EAGAIN;
		sms.copy = copy;
		sms.parts = parts;
		sms.found = sms.part = 0;
		memset(sms.data, 0, sizeof(sms.data));
	}
	pthread_mutex_unlock(&pin_mutex);
	return rc;
}

int osmo_l23_sim_sms_start(unsigned record, uint32_t *ticket) {
	return sms_start(record, NULL, 0, ticket);
}

int osmo_l23_sim_sms_append(uint8_t *data, unsigned count, uint32_t *ticket) {
	if (!data || !count || count > sizeof(sms.slots))
		return -EINVAL;
	for (unsigned i = 0; i < count; i++) {
		uint8_t status = data[i * L23_SIM_SMS_SIZE];
		if (status != 1 && status != 3 && status != 5 && status != 7)
			return -EINVAL;
	}
	return sms_start(1, data, count, ticket);
}

int osmo_l23_sim_sms_result(uint32_t ticket) {
	pthread_mutex_lock(&pin_mutex);
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	sms_expire(now);
	int rc = ticket && ticket == sms.ticket && sms.phase != SMS_READ ? sms.result : -ECANCELED;
	if (!rc) {
		rc = sms.slots[0];
		sms_cancel(-ECANCELED);
	}
	pthread_mutex_unlock(&pin_mutex);
	return rc;
}

int osmo_l23_sim_sms_updating(uint32_t handle, unsigned record) {
	pthread_mutex_lock(&pin_mutex);
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	sms_expire(now);
	int valid = handle && sms.handle == handle && sms.phase == SMS_WRITE &&
	        sms.index == record && sms.result == -EAGAIN && !suspended;
	pthread_mutex_unlock(&pin_mutex);
	return valid;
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
	int rc = ticket == sms.ticket && sms.phase == SMS_READ ? sms.result : -ECANCELED;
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

static void sms_dispatch(struct osmocom_ms *ms);

static int sms_advance(struct osmocom_ms *ms, const struct msgb *msg) {
	const struct sim_hdr *sh = (const struct sim_hdr *)msg->data;
	const uint8_t *raw = (const uint8_t *)(sh + 1);
	if (!ms->subscr.sim_valid || sh->job_type != SIM_JOB_OK)
		return -EIO;
	if (sms.phase == SMS_WRITE) {
		sms.phase = SMS_VERIFY;
	} else {
		if (msg->len != sizeof(*sh) + sizeof(sms.data))
			return -EIO;
		if (sms.phase == SMS_READ) {
			memcpy(sms.data, raw, sizeof(sms.data));
			return 0;
		}
		if (sms.count < sms.index || (sms.capacity && sms.capacity != sms.count))
			return -EIO;
		if (sms.phase == SMS_VERIFY) {
			if (memcmp(sms.copy + sms.part * sizeof(sms.data), raw, sizeof(sms.data)))
				return -EIO;
			if (++sms.part == sms.parts)
				return 0;
			sms.index = sms.slots[sms.part];
			sms.phase = SMS_RECHECK;
		} else if (sms.phase == SMS_RECHECK) {
			if (raw[0])
				return -ESTALE;
			sms.phase = SMS_WRITE;
		} else {
			sms.capacity = sms.count;
			if (!raw[0])
				sms.slots[sms.found++] = sms.index;
			if (sms.found == sms.parts) {
				sms.index = sms.slots[0];
				sms.phase = sms.parts == 1 ? SMS_WRITE : SMS_RECHECK;
			} else if (sms.index == sms.count) {
				return -ENOSPC;
			} else {
				sms.index++;
			}
		}
	}
	sms.pending = sms.index;
	sms_dispatch(ms);
	return sms.result;
}

static void sms_reply(struct osmocom_ms *ms, struct msgb *msg) {
	struct sim_hdr *sh = (struct sim_hdr *)msg->data;
	sim_close(ms, sh->handle);
	pthread_mutex_lock(&pin_mutex);
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	sms_expire(now);
	if (sms.handle == (uint32_t)sh->handle) {
		sms.handle = 0;
		if (sms.result == -EAGAIN) {
			/* Bound each SIM operation, including long free-slot scans. */
			sms.deadline = now;
			sms.deadline.tv_sec += 5;
			sms.result = sms_advance(ms, msg);
			if (sms.copy && sms.result != -EAGAIN)
				sms_cancel(sms.result);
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
		sms_cancel(-ENODEV);
		return;
	}
	uint32_t handle = sim_open(ms, sms_reply);
	unsigned job = sms.phase == SMS_WRITE ? SIM_JOB_UPDATE_RECORD : SIM_JOB_READ_RECORD;
	struct msgb *msg = handle ? gsm_sim_msgb_alloc(handle, job) : NULL;
	if (!msg) {
		if (handle)
			sim_close(ms, handle);
		sms_cancel(-ENOMEM);
		return;
	}
	struct sim_hdr *sh = (struct sim_hdr *)msg->data;
	sh->path[0] = 0x7f10; /* DF TELECOM */
	sh->path[1] = 0;
	sh->file = 0x6f3c;
	sh->rec_no = record;
	sh->rec_mode = 4; /* absolute */
	if (sms.phase == SMS_WRITE)
		memcpy(msgb_put(msg, sizeof(sms.data)), sms.copy + sms.part * sizeof(sms.data),
		        sizeof(sms.data));
	sms.handle = handle;
	sms.index = record;
	sms.count = 0;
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

/* The card's verdict is told by l1.c, which sees its status word. */
static void code_reply(struct osmocom_ms *ms, struct msgb *msg) {
	sim_close(ms, ((struct sim_hdr *)msg->data)->handle);
	msgb_free(msg);
}

static bool on_call(void) {
	struct l23_call call;

	return osmo_l23_call_status(&call) == 0 && call.state != L23_CALL_NONE &&
	       call.state != L23_CALL_ENDED;
}

static void refresh_again(void *data) {
	(void)data;
	(void)eventfd_write(wake_fd, 1);
}

static void code_run(struct osmocom_ms *ms, const struct sim_code *c) {
	static const uint8_t jobs[] = {
	        [L23_SIM_CHANGE_PIN] = SIM_JOB_PIN1_CHANGE,
	        [L23_SIM_CHANGE_PIN2] = SIM_JOB_PIN2_CHANGE,
	        [L23_SIM_UNBLOCK_PIN2] = SIM_JOB_PIN2_UNBLOCK,
	        [L23_SIM_PIN_ON] = SIM_JOB_PIN1_ENABLE,
	        [L23_SIM_PIN_OFF] = SIM_JOB_PIN1_DISABLE,
	};
	struct msgb *msg = NULL;
	uint32_t handle = 0;

	if (ms && ms->started && ms->subscr.sim_valid && !ms->subscr.sim_pin_required &&
	    (handle = sim_open(ms, code_reply)) != 0)
		msg = gsm_sim_msgb_alloc(handle, jobs[c->code]);
	if (!msg) {
		if (handle)
			sim_close(ms, handle);
		siegsm_event_code_result(c->code, SIEGSM_PIN_ERROR, 0);
		return;
	}
	memcpy(msgb_put(msg, strlen(c->now) + 1), c->now, strlen(c->now) + 1);
	memcpy(msgb_put(msg, strlen(c->next) + 1), c->next, strlen(c->next) + 1);
	sim_job(ms, msg);
}

int osmo_l23_sim_refresh(void) {
	if (wake_fd < 0)
		return -ENOTCONN;
	if (on_call())
		return -EBUSY;
	pthread_mutex_lock(&pin_mutex);
	refresh_due = true;
	pthread_mutex_unlock(&pin_mutex);
	return eventfd_write(wake_fd, 1) == 0 ? 0 : -EIO;
}

/* True: the card is to be read right away, because the network had refused it. */
static bool refresh(struct osmocom_ms *ms) {
	bool wait = ms->started && ms->subscr.sim_valid && !removed;

	if (wait && l23_files_card() && !on_call()) {
		removed = gsm_subscr_remove(ms) == 0;
		wait = false;
	}
	if (wait) {
		osmo_timer_schedule(&refresh_timer, 1, 0);
		return false;
	}
	pthread_mutex_lock(&pin_mutex);
	refresh_due = false;
	pthread_mutex_unlock(&pin_mutex);
	return !ms->subscr.sim_valid;
}

static int wake_read(struct osmo_fd *ofd, unsigned int what) {
	eventfd_t count;
	char pin[sizeof(pin_pending)], puk[sizeof(puk_pending)];
	struct sim_code code;
	struct osmocom_ms *ms;

	(void)what;

	if (eventfd_read(ofd->fd, &count) != 0)
		return 0;
	pthread_mutex_lock(&pin_mutex);
	memcpy(pin, pin_pending, sizeof(pin));
	memcpy(puk, puk_pending, sizeof(puk));
	memset(pin_pending, 0, sizeof(pin_pending));
	memset(puk_pending, 0, sizeof(puk_pending));
	code = code_pending;
	memset(&code_pending, 0, sizeof(code_pending));
	struct l23_fdn_change *change = change_pending;
	change_pending = NULL;
	bool off = suspended, lost = pin_lost;
	pin_lost = false;
	bool insert = !off && insert_pending;
	if (insert)
		insert_pending = false;
	bool look = look_pending, all = look_all;
	look_pending = look_all = false;
	bool changed = refresh_due;
	sms_dispatch(llist_empty(&ms_list) ? NULL :
	        llist_first_entry(&ms_list, struct osmocom_ms, entity));
	pthread_mutex_unlock(&pin_mutex);
	if (code.due) {
		code_run(off || llist_empty(&ms_list) ? NULL :
		        llist_first_entry(&ms_list, struct osmocom_ms, entity), &code);
		memset(&code, 0, sizeof(code));
	}
	if (change)
		l23_fdn_change_run(off || llist_empty(&ms_list) ? NULL :
		        llist_first_entry(&ms_list, struct osmocom_ms, entity), change);
	if (off)
		l23_look_stop();
	else if (look)
		l23_look_run(llist_empty(&ms_list) ? NULL :
		        llist_first_entry(&ms_list, struct osmocom_ms, entity), all);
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
	if (changed && refresh(ms))
		insert = true;
	if (removed && !ms->subscr.sim_valid) {
		removed = false;
		insert = true;
	}
	/* What the mobile app's VTY command "sim reader" does on a running phone. */
	if (insert && !ms->subscr.sim_valid && ms->started)
		gsm_subscr_insert(ms);
	if (lost)
		osmo_l23_subscr_pin_lost(ms);
	if (puk[0])
		gsm_subscr_sim_pin(ms, puk, pin, 99); /* 99: unblock */
	else if (pin[0])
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
	osmo_timer_setup(&refresh_timer, refresh_again, NULL);
	osmo_fd_setup(&wake_oftd, fd, OSMO_FD_READ, wake_read, NULL, 0);
	if (osmo_fd_register(&wake_oftd) != 0) {
		close(fd);
		wake_oftd.fd = -1;
		return;
	}
	wake_fd = fd;
}

static bool digits(const char *s, size_t min, size_t max) {
	size_t n = strlen(s);

	return n >= min && n <= max && strspn(s, "0123456789") == n;
}

static int pin_queue(const char *puk, const char *pin) {
	int ret = 0;

	if (wake_fd < 0)
		return -ENOTCONN;
	if (!digits(pin, 4, PIN_MAX) || (puk && !digits(puk, PUK_LEN, PUK_LEN)))
		return -EINVAL;
	pthread_mutex_lock(&pin_mutex);
	if (pin_pending[0]) {
		ret = -EBUSY;
	} else {
		strcpy(pin_pending, pin);
		if (puk)
			strcpy(puk_pending, puk);
		ret = eventfd_write(wake_fd, 1) == 0 ? 0 : -EIO;
		if (ret != 0)
			pin_pending[0] = puk_pending[0] = '\0';
	}
	pthread_mutex_unlock(&pin_mutex);
	return ret;
}

int osmo_l23_sim_pin(const char *pin) {
	return pin_queue(NULL, pin);
}

int osmo_l23_sim_unblock(const char *puk, const char *new_pin) {
	return puk ? pin_queue(puk, new_pin) : -EINVAL;
}

int osmo_l23_sim_code(enum l23_sim_code code, const char *now, const char *new_code) {
	bool sets = code == L23_SIM_CHANGE_PIN || code == L23_SIM_CHANGE_PIN2 ||
	            code == L23_SIM_UNBLOCK_PIN2;
	int ret = 0;

	if (wake_fd < 0)
		return -ENOTCONN;
	if ((unsigned)code > L23_SIM_PIN_OFF || !now || sets != !!new_code ||
	    !digits(now, code == L23_SIM_UNBLOCK_PIN2 ? PUK_LEN : 4, PIN_MAX) ||
	    (sets && !digits(new_code, 4, PIN_MAX)))
		return -EINVAL;
	pthread_mutex_lock(&pin_mutex);
	if (code_pending.due || change_pending) {
		ret = -EBUSY;
	} else {
		code_pending.due = true;
		code_pending.code = code;
		strcpy(code_pending.now, now);
		if (sets)
			strcpy(code_pending.next, new_code);
		if (eventfd_write(wake_fd, 1) != 0) {
			ret = -EIO;
			memset(&code_pending, 0, sizeof(code_pending));
		}
	}
	pthread_mutex_unlock(&pin_mutex);
	return ret;
}

int l23_sim_change_queue(struct l23_fdn_change *change) {
	int ret = 0;

	if (wake_fd < 0)
		return -ENOTCONN;
	pthread_mutex_lock(&pin_mutex);
	if (code_pending.due || change_pending) {
		ret = -EBUSY;
	} else {
		change_pending = change;
		if (eventfd_write(wake_fd, 1) != 0) {
			change_pending = NULL;
			ret = -EIO;
		}
	}
	pthread_mutex_unlock(&pin_mutex);
	return ret;
}

void osmo_l23_sim_pin_lost(void) {
	pthread_mutex_lock(&pin_mutex);
	if (wake_fd >= 0) {
		pin_lost = true;
		(void)eventfd_write(wake_fd, 1);
	}
	pthread_mutex_unlock(&pin_mutex);
}

int osmo_l23_sim_look(bool all) {
	int ret;

	if (wake_fd < 0)
		return -ENOTCONN;
	if (on_call())
		return -EBUSY;
	pthread_mutex_lock(&pin_mutex);
	ret = eventfd_write(wake_fd, 1) == 0 ? 0 : -EIO;
	if (ret == 0) {
		look_pending = true;
		look_all |= all;
		l23_look_queued();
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
