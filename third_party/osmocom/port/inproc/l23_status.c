/* SPDX-License-Identifier: MIT */
/*
 * The registration for the phone's status bar (api/osmo_l23_status.h): the first ms of the
 * app's list, its cell selection and the mobility management's idle substate. The home network is the one whose PLMN starts the SIM's IMSI.
 *
 * Leaving idle for a connection (a location update) resyncs the serving cell, which forgets its
 * level (rla_c_dbm -128) until the next measurement period, or unselects it: a phone whose
 * updates fail showed 0 bars at every attempt. The last level measured on the camped cell is
 * kept for those times.
 */
#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <osmocom/bb/common/networks.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/select.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/utils.h>
#include <osmocom/gsm/gsm23003.h>
#include <osmocom/gsm/gsm48.h>

#include <siegsm/l23/osmo_l23_cell.h>
#include <siegsm/l23/osmo_l23_status.h>

#include "l23_names.h"
#include "l23_network.h"

__attribute__((weak)) void osmo_l23_network_update(void);

static void (*volatile loop_hook)(void);

void osmo_l23_set_loop_hook(void (*hook)(void)) {
	loop_hook = hook;
}

/* The app's main loop calls this instead of osmo_select_main() (CMakeLists.txt). */
int osmo_port_select_main(int polling);

int osmo_port_select_main(int polling) {
	int rc = osmo_select_main(polling);
	void (*hook)(void) = loop_hook;

	osmo_l23_cell_update();
	if (osmo_l23_network_update)
		osmo_l23_network_update();
	if (hook)
		hook();
	return rc;
}

static uint8_t bars(int dbm) {
	return dbm >= -75 ? 4 : dbm >= -85 ? 3 : dbm >= -95 ? 2 : dbm >= -105 ? 1 : 0;
}

/* Since the last registration, a location update failed: T3211 runs or ran, the counter moved,
   random access failed, or the network rejected it (limited service). */
static bool update_failed(const struct gsm48_mmlayer *mm, int service) {
	return osmo_timer_pending(&mm->t3211) || mm->start_t3211 || mm->lupd_attempt ||
	       mm->lupd_ra_failure || service == GSM48_MM_SST_LIMITED_SERVICE;
}

/* MM leaves idle for a service request, paging response or connection.
 * new_mm_state() clears substate until the channel is released and the
 * cell is selected again. None of those steps is a location update. */
static bool normal_connection(const struct osmocom_ms *ms) {
	const struct gsm48_mmlayer *mm = &ms->mmlayer;

	switch (mm->state) {
	case GSM48_MM_ST_WAIT_RR_CONN_MM_CON:
	case GSM48_MM_ST_WAIT_OUT_MM_CONN:
	case GSM48_MM_ST_MM_CONN_ACTIVE:
	case GSM48_MM_ST_WAIT_ADD_OUT_MM_CON:
	case GSM48_MM_ST_WAIT_NETWORK_CMD:
		return mm->mr_substate == GSM48_MM_SST_NORMAL_SERVICE &&
		       ms->subscr.ustate == GSM_SIM_U1_UPDATED && ms->subscr.lai.lac &&
		       ms->shutdown == MS_SHUTDOWN_NONE && !mm->lupd_pending &&
		       !update_failed(mm, mm->substate);
	default:
		return false;
	}
}

int osmo_l23_status(struct l23_status *out) {
	static struct {
		bool valid, failed;
		uint16_t arfcn;
		uint8_t signal;
	} held;
	struct osmocom_ms *ms;
	const struct gsm322_cellsel *cs;
	const struct gsm48_mmlayer *mm;
	const struct osmo_plmn_id *plmn;

	/* Before the app's main() the list is all zero, not yet its own head. */
	if (!ms_list.next || llist_empty(&ms_list))
		return -ENOTCONN;
	ms = llist_first_entry(&ms_list, struct osmocom_ms, entity);
	if (!ms->started)
		return -ENOTCONN;
	cs = &ms->cellsel;
	mm = &ms->mmlayer;
	plmn = &cs->sel_cgi.lai.plmn;
	memset(out, 0, sizeof(*out));
	OSMO_STRLCPY_ARRAY(out->msisdn, ms->subscr.msisdn);
	if (ms->subscr.sim_pin_required) {
		out->registration = L23_PIN_REQUIRED;
	} else if (!ms->subscr.sim_valid) {
		out->registration = L23_OFF;
	} else {
		int service = mm->substate;
		if (normal_connection(ms)) {
			/* Cell selection may clear sel_cgi after leaving idle. */
			plmn = &ms->subscr.lai.plmn;
			service = GSM48_MM_SST_NORMAL_SERVICE;
		}
		if (update_failed(mm, service))
			held.failed = true;
		switch (service) {
		case GSM48_MM_SST_NO_CELL_AVAIL:
		case GSM48_MM_SST_PLMN_SEARCH:
		case GSM48_MM_SST_PLMN_SEARCH_NORMAL:
			out->registration = L23_SEARCHING;
			break;
		case GSM48_MM_SST_NORMAL_SERVICE: {
			char *imsi = ms->subscr.imsi;
			out->registration = strlen(imsi) >= 6 &&
			                    gsm_match_mnc(plmn->mcc, plmn->mnc, plmn->mnc_3_digits, imsi) ?
			                    L23_REGISTERED : L23_ROAMING;
			break;
		}
		case GSM48_MM_SST_NO_IMSI:
			out->registration = L23_OFF;
			break;
		default:
			out->registration = L23_UNREGISTERED;
			break;
		}
	}
	if (out->registration == L23_REGISTERED || out->registration == L23_ROAMING)
		held.failed = false;
	if (out->registration == L23_UNREGISTERED)
		out->update = held.failed ? L23_UPDATE_FAILED : L23_UPDATE_PENDING;
	if (cs->selected && cs->rla_c_dbm > -128) {
		out->signal = bars(cs->rla_c_dbm);
		held.valid = true;
		held.arfcn = cs->sel_arfcn;
		held.signal = out->signal;
	} else if (held.valid && out->registration != L23_SEARCHING &&
	           (mm->state != GSM48_MM_ST_MM_IDLE ||
	            (cs->selected && cs->sel_arfcn == held.arfcn))) {
		out->signal = held.signal;
	} else if (cs->selected) {
		out->signal = bars(cs->rla_c_dbm);
	}
	if (out->registration == L23_SEARCHING || out->registration == L23_OFF)
		held.valid = false;
	if (cs->selected || plmn == &ms->subscr.lai.plmn)
		l23_network_names(plmn, plmn == &ms->subscr.lai.plmn ? ms->subscr.lai.lac : cs->sel_cgi.lai.lac,
		        ms->subscr.imsi, out);
	return 0;
}
