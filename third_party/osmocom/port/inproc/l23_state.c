/* SPDX-License-Identifier: MIT */
/*
 * What the stack is doing, for services/telephony's state line (osmo_l23_state(),
 * siegsm/l23/osmo_l23_status.h): the mobility management's state, the camp, and the packet side's
 * attach. A GPRS attach's result reaches only the GMM callback that the modem app installs, so
 * that callback is wrapped (-Wl,--wrap=osmo_gprs_gmm_prim_set_up_cb, target siegsm) to count a
 * failed attach before the app takes it.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/networks.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/bb/modem/modem.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/utils.h>
#include <osmocom/gprs/gmm/gmm_prim.h>
#include <osmocom/gsm/gsm23003.h>

#include <siegsm/l23/osmo_l23_status.h>

extern const char *gsm48_mm_state_names[];
extern const char *gsm48_mm_substate_names[];

static osmo_gprs_gmm_prim_up_cb app_up_cb;
static volatile uint32_t attach_failures;
static volatile uint8_t attach_cause;

static int counting_up_cb(struct osmo_gprs_gmm_prim *prim, void *data) {
	if (prim->oph.sap == OSMO_GPRS_GMM_SAP_GMMREG &&
	    OSMO_PRIM_HDR(&prim->oph) == OSMO_PRIM(OSMO_GPRS_GMM_GMMREG_ATTACH, PRIM_OP_CONFIRM) &&
	    !prim->gmmreg.attach_cnf.accepted) {
		attach_cause = prim->gmmreg.attach_cnf.rej.cause;
		attach_failures++;
	}
	return app_up_cb ? app_up_cb(prim, data) : 0;
}

void __real_osmo_gprs_gmm_prim_set_up_cb(osmo_gprs_gmm_prim_up_cb up_cb, void *up_user_data);

void __wrap_osmo_gprs_gmm_prim_set_up_cb(osmo_gprs_gmm_prim_up_cb up_cb, void *up_user_data) {
	app_up_cb = up_cb;
	__real_osmo_gprs_gmm_prim_set_up_cb(up_cb ? counting_up_cb : NULL, up_user_data);
}

int osmo_l23_state(struct l23_state *out) {
	struct osmocom_ms *ms;

	memset(out, 0, sizeof(*out));
	out->arfcn = -1;
	out->rxlev_dbm = -128;
	out->attach_failures = attach_failures;
	out->attach_cause = attach_cause;
	if (!ms_list.next || llist_empty(&ms_list))
		return -ENOTCONN;
	ms = llist_first_entry(&ms_list, struct osmocom_ms, entity);
	if (!ms->started)
		return -ENOTCONN;
	const struct gsm48_mmlayer *mm = &ms->mmlayer;
	const struct gsm322_cellsel *cs = &ms->cellsel;

	OSMO_STRLCPY_ARRAY(out->mm, gsm48_mm_state_names[mm->state]);
	if (mm->state == GSM48_MM_ST_MM_IDLE)
		OSMO_STRLCPY_ARRAY(out->mm_idle, gsm48_mm_substate_names[mm->substate]);
	out->gmm = app_data.modem_state == MODEM_ST_ATTACHED  ? L23_GMM_ATTACHED :
	           app_data.modem_state == MODEM_ST_ATTACHING ? L23_GMM_ATTACHING :
	                                                        L23_GMM_IDLE;
	if (cs->selected) {
		const struct osmo_plmn_id *p = &cs->sel_cgi.lai.plmn;

		out->arfcn = (int16_t)cs->sel_arfcn;
		/* 0 while MM waits for an RR connection: not a measurement */
		if (cs->rla_c_dbm < 0)
			out->rxlev_dbm = (int16_t)cs->rla_c_dbm;
		snprintf(out->plmn, sizeof(out->plmn), "%s-%s", osmo_mcc_name(p->mcc),
		         osmo_mnc_name(p->mnc, p->mnc_3_digits));
	}
	out->lu_attempts = mm->lupd_attempt;
	out->lu_cause = mm->lupd_rej_cause;
	out->lu_waiting = osmo_timer_pending(&mm->t3211) || mm->start_t3211;
	out->limited = mm->state == GSM48_MM_ST_MM_IDLE && mm->substate == GSM48_MM_SST_LIMITED_SERVICE;
	out->no_cell = mm->state == GSM48_MM_ST_MM_IDLE && mm->substate == GSM48_MM_SST_NO_CELL_AVAIL;
	out->searching = mm->state == GSM48_MM_ST_MM_IDLE &&
	                 (mm->substate == GSM48_MM_SST_PLMN_SEARCH ||
	                  mm->substate == GSM48_MM_SST_PLMN_SEARCH_NORMAL);
	return 0;
}
