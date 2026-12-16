/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <poll.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/subscriber.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/core/select.h>
#include "osmo_l23_sim.h"

LLIST_HEAD(ms_list);
static struct osmocom_ms phone;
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

int gsm_subscr_sim_pin(struct osmocom_ms *ms, const char *pin, const char *pin2, int8_t mode) {
	assert(0);
	return -1;
}

static void dispatch(void) {
	struct pollfd fd = {.fd = wake->fd, .events = POLLIN};
	assert(poll(&fd, 1, 0) == 1);
	assert(wake->cb(wake, OSMO_FD_READ) == 0);
}

int main(void) {
	osmo_l23_sim_init();
	osmo_l23_sim_suspend();
	dispatch();
	assert(!osmo_l23_sim_detaching());
	osmo_l23_sim_resume();
	dispatch();
	llist_add(&phone.entity, &ms_list);
	phone.started = phone.subscr.sim_valid = true;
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
	return 0;
}
