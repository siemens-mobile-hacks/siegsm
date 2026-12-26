/* SPDX-License-Identifier: MIT */
/*
 * Switches fixed dialling and writes its list, as the user asked: PIN2 once, if one was typed, then the
 * command it is for (FW89's doc/hw/stock-sim.md 2.8, GSM 11.11 8.14, 8.15 and 9.3). A change that got
 * no verdict isn't repeated; the card's files tell what it did.
 */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/sim.h>
#include <osmocom/core/msgb.h>

#include <siegsm/l23/osmo_l23_fdn.h>
#include <siegsm/l23/osmo_l23_sim.h>
#include <siegsm/l1.h>

#include "../../../../src/events.h"
#include "l23_files.h"

struct l23_fdn_change {
	enum l23_sim_code code;
	char pin2[9]; /* "": the card has accepted it since its reset */
	uint8_t record;
	uint8_t data[255];
	size_t n;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static bool busy; /* under the lock: from the request to its result */

/* layer23's thread */
static struct l23_fdn_change *now;
static uint32_t handle;

static void end(enum siegsm_pin_result result, uint8_t tries) {
	enum l23_sim_code code = now->code;

	memset(now, 0, sizeof(*now));
	free(now);
	now = NULL;
	handle = 0;
	pthread_mutex_lock(&lock);
	busy = false;
	pthread_mutex_unlock(&lock);
	siegsm_event_code_result(code, result, tries);
}

static void job(struct osmocom_ms *ms, uint8_t type, uint16_t file, const void *data, size_t n,
                void (*done)(struct osmocom_ms *ms, struct msgb *msg)) {
	handle = sim_open(ms, done);
	struct msgb *msg = handle ? gsm_sim_msgb_alloc(handle, type) : NULL;

	if (!msg) {
		if (handle)
			sim_close(ms, handle);
		end(SIEGSM_PIN_ERROR, 0);
		return;
	}
	struct sim_hdr *sh = (struct sim_hdr *)msg->data;
	sh->path[0] = DF_TELECOM;
	sh->path[1] = 0;
	sh->file = file;
	sh->rec_no = now->record;
	sh->rec_mode = 4; /* absolute */
	memcpy(msgb_put(msg, n), data, n);
	sim_job(ms, msg);
}

/* Whether this is the answer to the job on its way; it is over either way. */
static bool answer(struct osmocom_ms *ms, struct msgb *msg, bool *ok, bool *access) {
	const struct sim_hdr *sh = (const struct sim_hdr *)msg->data;
	bool ours = now && (uint32_t)sh->handle == handle;

	*ok = sh->job_type == SIM_JOB_OK;
	/* sim.c tells 98 04 and 98 40, a code that is missing, with the cause and the tries. */
	*access = !*ok && msg->len == sizeof(*sh) + 2;
	sim_close(ms, sh->handle);
	msgb_free(msg);
	return ours;
}

static void changed(struct osmocom_ms *ms, struct msgb *msg) {
	static const uint8_t blank[13] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
	                                  0xff, 0xff, 0xff, 0xff, 0xff};
	bool ok, access;

	if (!answer(ms, msg, &ok, &access))
		return;
	if (ok && now->code == L23_SIM_FDN_WRITE) {
		unsigned extension = l23_fdn_written(now->record, now->data, now->n);
		if (extension)
			l23_sim_update(DF_TELECOM, 0x6f4b, (uint8_t)extension, blank, sizeof(blank));
	} else if (ok) {
		l23_fdn_switched(now->code == L23_SIM_FDN_ON);
	}
	if (ok) {
		end(SIEGSM_PIN_OK, 0);
	} else if (access && !now->pin2[0]) {
		int tries = l1_pin2_tries();
		end(tries ? SIEGSM_PIN_WRONG : SIEGSM_PIN_BLOCKED, tries > 0 ? (uint8_t)tries : 0);
	} else {
		end(SIEGSM_PIN_ERROR, 0);
		l23_fdn_unsure();
	}
}

static void change(struct osmocom_ms *ms) {
	if (now->code == L23_SIM_FDN_WRITE)
		job(ms, SIM_JOB_UPDATE_RECORD, 0x6f3b, now->data, now->n, changed);
	else
		job(ms, now->code == L23_SIM_FDN_ON ? SIM_JOB_INVALIDATE : SIM_JOB_REHABILITATE, 0x6f3a, "", 0,
		    changed);
}

static void verified(struct osmocom_ms *ms, struct msgb *msg) {
	bool ok, access;
	uint8_t tries;

	if (!answer(ms, msg, &ok, &access))
		return;
	enum siegsm_pin_result result = l1_pin2_verdict(&tries);
	if (ok && result == SIEGSM_PIN_OK)
		change(ms);
	else
		end(result == SIEGSM_PIN_OK ? SIEGSM_PIN_ERROR : result, tries);
}

void l23_fdn_change_run(struct osmocom_ms *ms, struct l23_fdn_change *c) {
	now = c;
	if (!ms || !ms->started || !ms->subscr.sim_valid || ms->subscr.sim_pin_required)
		end(SIEGSM_PIN_ERROR, 0);
	else if (now->pin2[0])
		job(ms, SIM_JOB_PIN2_UNLOCK, 0, now->pin2, strlen(now->pin2) + 1, verified);
	else
		change(ms);
}

/* The card has gone, or is read anew. */
void l23_fdn_change_forget(void) {
	if (now)
		end(SIEGSM_PIN_ERROR, 0);
}

static int request(enum l23_sim_code code, const char *pin2, unsigned record, const char *name,
                   const char *number) {
	size_t n = pin2 ? strlen(pin2) : 0;

	if (pin2 && (n < 4 || n > 8 || strspn(pin2, "0123456789") != n))
		return -EINVAL;
	struct l23_fdn_change *c = calloc(1, sizeof(*c));
	if (!c)
		return -ENOMEM;
	c->code = code;
	c->record = (uint8_t)record;
	if (n)
		memcpy(c->pin2, pin2, n);
	int ret = code == L23_SIM_FDN_WRITE ? l23_fdn_encode(name, number, c->data, &c->n) : 0;
	if (!ret) {
		pthread_mutex_lock(&lock);
		ret = busy ? -EBUSY : l23_sim_change_queue(c);
		if (!ret)
			busy = true;
		pthread_mutex_unlock(&lock);
	}
	if (ret) {
		memset(c, 0, sizeof(*c));
		free(c);
	}
	return ret;
}

int osmo_l23_fdn_switch(bool on, const char *pin2) {
	int state = osmo_l23_fdn_state(), count = osmo_l23_fdn_count();

	if (count == -ENOTSUP)
		return count;
	if (state < 0)
		return -EAGAIN;
	if (state == on)
		return -EPERM;
	return request(on ? L23_SIM_FDN_ON : L23_SIM_FDN_OFF, pin2, 0, NULL, NULL);
}

int osmo_l23_fdn_write(unsigned record, const char *name, const char *number, const char *pin2) {
	struct l23_fdn_entry old;
	int ret = osmo_l23_fdn_get(record, &old);

	if (ret && ret != -EIO)
		return ret;
	return request(L23_SIM_FDN_WRITE, pin2, record, name, number);
}
