/* SPDX-License-Identifier: MIT */
/*
 * The registration for the phone's status bar (api/osmo_l23_status.h): the first ms of the
 * app's list, its cell selection, the mobility management's idle substate and the names the
 * network sent. The home network is the one whose PLMN starts the SIM's IMSI.
 */
#include <errno.h>
#include <string.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/utils.h>
#include <osmocom/gsm/gsm23003.h>
#include <osmocom/gsm/gsm48.h>

#include "osmo_l23_status.h"

int osmo_l23_status(struct l23_status *out) {
	struct osmocom_ms *ms;
	const struct gsm322_cellsel *cs;
	const struct gsm48_mmlayer *mm;
	const char *name;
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
		/* new_mm_state() clears the idle substate while connected.
		 * Keep the last confirmed registration for additional MM services
		 * (SMS during speech). A limited-service call cannot grant it. */
		int service = mm->substate;
		if ((mm->state == GSM48_MM_ST_MM_CONN_ACTIVE ||
		     mm->state == GSM48_MM_ST_WAIT_ADD_OUT_MM_CON) &&
		    mm->mr_substate == GSM48_MM_SST_NORMAL_SERVICE &&
		    ms->subscr.ustate == GSM_SIM_U1_UPDATED && ms->subscr.lai.lac) {
			/* Cell selection may clear sel_cgi after leaving idle. */
			plmn = &ms->subscr.lai.plmn;
			service = GSM48_MM_SST_NORMAL_SERVICE;
		}
		switch (service) {
		case GSM48_MM_SST_NO_CELL_AVAIL:
		case GSM48_MM_SST_PLMN_SEARCH:
		case GSM48_MM_SST_PLMN_SEARCH_NORMAL:
			out->registration = L23_SEARCHING;
			break;
		case GSM48_MM_SST_NORMAL_SERVICE: {
			const char *imsi = ms->subscr.imsi;
			size_t mnc = strlen(imsi) >= 6 && plmn->mnc_3_digits ? 3u : 2u;

			out->registration = strlen(imsi) >= 3u + mnc &&
			                    plmn->mcc == (uint16_t)(imsi[0] - '0') * 100 +
			                    (uint16_t)(imsi[1] - '0') * 10 + (uint16_t)(imsi[2] - '0') &&
			                    strncmp(osmo_mnc_name(plmn->mnc, plmn->mnc_3_digits), imsi + 3, mnc) == 0 ?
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
	if (cs->selected) {
		int dbm = cs->rla_c_dbm;

		out->signal = dbm >= -75 ? 4 : dbm >= -85 ? 3 : dbm >= -95 ? 2 : dbm >= -105 ? 1 : 0;
	}
	name = mm->name_short[0] ? mm->name_short : mm->name_long[0] ? mm->name_long :
	       (cs->selected || plmn == &ms->subscr.lai.plmn) ? osmo_plmn_name(plmn) : "";
	OSMO_STRLCPY_ARRAY(out->operator, name);
	return 0;
}
