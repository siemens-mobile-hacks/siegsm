/* SPDX-License-Identifier: MIT */
/* Exercise the phone's automatic attach path with a packet-ready cell. */
#include <assert.h>
#include <errno.h>
#include <osmocom/core/fsm.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/modem/gmm.h>
#include <osmocom/bb/modem/grr.h>
#include <osmocom/bb/modem/modem.h>
#include <siegsm/gsm_l1.h>

#include "l23_gprs_retry.h"

static struct osmocom_ms phone;
static unsigned requests;
static bool allowed, due = true;
static int result;

bool gsm_l1_transmit_on(void) { return allowed; }

bool osmo_l23_gprs_attach_due(struct osmocom_ms *ms) { return due; }

int modem_gmm_gmmreg_attach_req(const struct osmocom_ms *ms) {
	assert(ms == &phone && app_data.modem_state == MODEM_ST_ATTACHING);
	requests++;
	return result;
}

int main(void) {
	struct osmo_fsm_inst grr = {.state = GRR_ST_PACKET_IDLE};
	phone.grr_fi = &grr;
	phone.subscr.sim_valid = true;

	/* S68 calibration refusal and the user setting each prevent access.
	 * A stale configuration cannot override the radio's transmit gate. */
	for (unsigned i = 0; i < 3; ++i) {
		allowed = i == 2;
		phone.settings.no_lupd = i != 0;
		assert(modem_gprs_attach_if_needed(&phone) == 0);
		assert(!requests && app_data.modem_state == MODEM_ST_IDLE);
	}

	phone.settings.no_lupd = false;
	due = false;
	assert(modem_gprs_attach_if_needed(&phone) == 0);
	assert(!requests && app_data.modem_state == MODEM_ST_IDLE);
	due = true;
	result = -EIO;
	assert(modem_gprs_attach_if_needed(&phone) == -EIO);
	assert(requests == 1 && app_data.modem_state == MODEM_ST_IDLE);
	result = 0;
	assert(modem_gprs_attach_if_needed(&phone) == 0);
	assert(requests == 2 && app_data.modem_state == MODEM_ST_ATTACHING);
	assert(modem_gprs_attach_if_needed(&phone) == 0 && requests == 2);
	return 0;
}
