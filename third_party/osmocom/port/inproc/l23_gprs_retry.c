/* SPDX-License-Identifier: MIT */
/*
 * When the phone attaches for GPRS and activates its PDP contexts. libosmo-gprs runs one GMM or SM
 * procedure and reports how it ended; upstream's modem app attached again at once after a refusal,
 * and never activated a lost PDP context again. Here:
 *
 *   attach       tried again after T3311; after five failures in a row the packet identity is
 *                deleted and T3302 waited for (TS 24.008 4.7.3.1.5). Another routing area ends the
 *                wait. A congested network's T3346 is waited out wherever the phone is.
 *   refusals     causes 3, 6, 7 and 8 end packet service until the SIM is removed or GSM switched
 *                off; 11 and 14 forbid the network for a day at most, 12, 13 and 15 the location
 *                area (4.7.3.1.4) for 12 hours at most, as MM does for calls.
 *   detach by    attached again at once if the network asks for it, but not in a tight loop: a
 *   the network  registration that did not last counts as a failure. Without a cause, T3302.
 *   PDP context  tried again after 1, 2, 4, 8 and then every 12 minutes, at once (and once) if the
 *                network asks for it. Not again in this network after a cause that will not go
 *                away by itself (6.1.3.1.3).
 *
 * The causes also restrict calls for some of these. MM learns it from its own procedures, unless the
 * refused one was a combined one (l23_gprs_area.c, which also keeps the registration up to date).
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include <osmocom/bb/common/apn.h>
#include <osmocom/bb/common/apn_fsm.h>
#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/settings.h>
#include <osmocom/bb/modem/gmm.h>
#include <osmocom/bb/modem/modem.h>
#include <osmocom/bb/modem/sm.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/utils.h>
#include <osmocom/gprs/gmm/gmm_private.h>
#include <osmocom/gsm/gsm23003.h>
#include <osmocom/gsm/protocol/gsm_04_08_gprs.h>

#include "l23_apn.h"
#include "l23_gprs_area.h"
#include "l23_gprs_retry.h"
#include "l23_gprs_sim.h"

#define T3311_S 15u
#define T3302_S 720u
#define MAX_FAILURES 5u
#define PDP_FIRST_WAIT_S 60u
#define PDP_MAX_WAIT_S 720u
#define LASTED_S 60          /* a registration or a context this old was not a failure */
/* TS 24.008 4.1.1.2.1, 4.4.4.7: 12 to 24 hours. EL71 A0D4345A clears the areas every 12. */
#define FORGET_PLMN_S (24 * 3600)
#define FORGET_LA_S   (12 * 3600)
#define FORBIDDEN 4

static struct {
	struct osmo_timer_list attach, pdp, forget_plmn, forget_la;
	bool due;           /* inside the attach timer's call */
	bool blocked;       /* no packet service with this SIM */
	bool any_area_wait; /* another routing area does not end the wait */
	bool pdp_blocked;
	bool pdp_held; /* the activation waits for a routing area update */
	struct osmo_plmn_id pdp_blocked_plmn;
	uint8_t failures, pdp_failures;
	time_t attached_at, active_at; /* 0: not */
	struct osmo_routing_area_id area; /* the serving cell's, last seen */
	struct osmo_plmn_id plmn[FORBIDDEN];
	struct osmo_location_area_id la[FORBIDDEN];
	unsigned plmns, las; /* ever added: the lists are rings */
} r;

static time_t now_s(void) {
	struct timespec ts;

	osmo_clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + 1; /* never 0 */
}

static bool lasted(time_t since) {
	return since && now_s() - since >= LASTED_S;
}

/* The SIM's GMM entity. */
static struct gprs_gmm_entity *entity(const struct osmocom_ms *ms) {
	return g_gmm_ctx ? gprs_gmm_find_gmme_by_imsi(ms->subscr.imsi) : NULL;
}

/* ---- the identity the next attach uses ---- */

void osmo_l23_gprs_keep_identity(struct osmocom_ms *ms, const struct gprs_gmm_entity *g) {
	if (!g)
		return;
	ms->subscr.gprs.ptmsi = g->ptmsi;
	ms->subscr.gprs.ptmsi_sig = g->ptmsi_sig;
	ms->subscr.gprs.rai = g->ra;
	ms->subscr.gprs.rai_valid = true;
}

static void delete_identity(struct osmocom_ms *ms) {
	ms->subscr.gprs.ptmsi = GSM_RESERVED_TMSI;
	ms->subscr.gprs.ptmsi_sig = GSM_RESERVED_TMSI;
	ms->subscr.gprs.rai.lac = 0xfffe; /* TS 24.008 10.5.5.15: a deleted RAI */
	ms->subscr.gprs.rai.rac = 0xff;
	ms->subscr.gprs.rai_valid = false;
	ms->subscr.gprs.gu_state = GSM_SIM_GU2_NOT_UPDATED;
	osmo_l23_gprs_sim_forget_key(ms);
}

/* ---- forbidden networks and areas ---- */

static void forget_plmn(void *ms) {
	r.plmns = 0;
	modem_gprs_attach_if_needed(ms);
}

static void forget_la(void *ms) {
	r.las = 0;
	modem_gprs_attach_if_needed(ms);
}

static void forbid(struct osmocom_ms *ms, bool plmn) {
	const struct osmo_location_area_id *lai = &ms->cellsel.sel_cgi.lai;

	if (plmn) {
		r.plmn[r.plmns++ % FORBIDDEN] = lai->plmn;
		osmo_timer_setup(&r.forget_plmn, forget_plmn, ms);
		osmo_timer_schedule(&r.forget_plmn, FORGET_PLMN_S, 0);
	} else {
		r.la[r.las++ % FORBIDDEN] = *lai;
		if (!osmo_timer_pending(&r.forget_la)) {
			osmo_timer_setup(&r.forget_la, forget_la, ms);
			osmo_timer_schedule(&r.forget_la, FORGET_LA_S, 0);
		}
	}
	LOGP(DGMM, LOGL_NOTICE, "No packet service in %s\n",
	     plmn ? osmo_plmn_name(&lai->plmn) : osmo_lai_name(lai));
}

static bool forbidden(const struct osmocom_ms *ms) {
	const struct osmo_location_area_id *lai = &ms->cellsel.sel_cgi.lai;

	for (unsigned i = 0; i < OSMO_MIN(r.plmns, FORBIDDEN); i++) {
		if (!osmo_plmn_cmp(&r.plmn[i], &lai->plmn))
			return true;
	}
	for (unsigned i = 0; i < OSMO_MIN(r.las, FORBIDDEN); i++) {
		if (!osmo_lai_cmp(&r.la[i], lai))
			return true;
	}
	return false;
}

bool osmo_l23_gprs_allowed(const struct osmocom_ms *ms) {
	return !r.blocked && !forbidden(ms);
}

void osmo_l23_gprs_forbid_area(struct osmocom_ms *ms) {
	forbid(ms, false);
}

/* ---- the attach ---- */

bool osmo_l23_gprs_attach_waits(void) {
	struct timeval left;

	return osmo_timer_pending(&r.attach) && !osmo_timer_remaining(&r.attach, NULL, &left) && left.tv_sec > 0;
}

static void attach_timer(void *data) {
	r.due = true;
	modem_gprs_attach_if_needed(data);
	r.due = false;
}

static void attach_in(struct osmocom_ms *ms, unsigned long seconds, bool any_area) {
	r.any_area_wait = any_area;
	osmo_timer_setup(&r.attach, attach_timer, ms);
	osmo_timer_schedule(&r.attach, seconds, 0);
	if (seconds)
		LOGP(DGMM, LOGL_NOTICE, "Next GPRS attach in %lu s\n", seconds);
}

bool osmo_l23_gprs_attach_due(struct osmocom_ms *ms) {
	if (r.blocked || forbidden(ms))
		return false;
	if (r.due)
		return true;
	if (!osmo_timer_pending(&r.attach))
		attach_in(ms, 0, false);
	return false;
}

static void wait_t3302(struct osmocom_ms *ms) {
	const struct gprs_gmm_entity *g = entity(ms);

	r.failures = 0;
	attach_in(ms, g && g->t3302 ? g->t3302 : T3302_S, false);
}

/* One more failure in a row: the next attach after first_wait at first, then T3311, then T3302. */
static void attach_again(struct osmocom_ms *ms, unsigned long first_wait) {
	if (++r.failures >= MAX_FAILURES) {
		delete_identity(ms);
		wait_t3302(ms);
	} else {
		attach_in(ms, r.failures == 1 ? first_wait : T3311_S, false);
	}
}

/* No packet service, as a GPRS attach's or RAU's reject or a detach request says (TS 24.008
 * 4.7.3.1.4, 4.7.4.2.2, 4.7.5.1.4). */
static void refused(struct osmocom_ms *ms, uint8_t cause) {
	const struct gprs_gmm_entity *g = entity(ms);

	switch (cause) {
	case GMM_CAUSE_ILLEGAL_MS:
	case GMM_CAUSE_ILLEGAL_ME:
	case GMM_CAUSE_GPRS_NOTALLOWED:
	case GMM_CAUSE_GPRS_OTHER_NOTALLOWED:
		delete_identity(ms);
		r.blocked = true;
		LOGP(DGMM, LOGL_NOTICE, "No packet service with this SIM\n");
		break;
	case GMM_CAUSE_PLMN_NOTALLOWED:
	case GMM_CAUSE_NO_GPRS_PLMN:
		delete_identity(ms);
		forbid(ms, true);
		break;
	case GMM_CAUSE_LA_NOTALLOWED:
	case GMM_CAUSE_ROAMING_NOTALLOWED:
	case GMM_CAUSE_NO_SUIT_CELL_IN_LA:
		delete_identity(ms);
		forbid(ms, false);
		break;
	case GMM_CAUSE_MS_ID_NOT_DERIVED:
		delete_identity(ms);
		attach_again(ms, 0);
		break;
	case GMM_CAUSE_IMPL_DETACHED:
		attach_again(ms, 0);
		break;
	case GMM_CAUSE_CONGESTION:
		if (g && g->t3346) {
			attach_in(ms, g->t3346, true);
			break;
		}
		attach_again(ms, T3311_S);
		break;
	case GMM_CAUSE_SEM_INCORR_MSG:
	case GMM_CAUSE_INV_MAND_INFO:
	case GMM_CAUSE_MSGT_NOTEXIST_NOTIMPL:
	case GMM_CAUSE_IE_NOTEXIST_NOTIMPL:
	case GMM_CAUSE_PROTO_ERR_UNSPEC:
		/* 4.7.3.1.5 d): the same request would get the same answer */
		r.failures = MAX_FAILURES - 1;
		attach_again(ms, T3311_S);
		break;
	default:
		attach_again(ms, T3311_S);
		break;
	}
}

/* ---- PDP contexts ---- */

static void pdp_activate(void *data) {
	struct osmocom_ms *ms = data;
	const struct gprs_gmm_entity *g = entity(ms);
	struct osmobb_apn *apn;

	if (app_data.modem_state != MODEM_ST_ATTACHED)
		return;
	if (r.pdp_blocked && !osmo_plmn_cmp(&r.pdp_blocked_plmn, &ms->cellsel.sel_cgi.lai.plmn))
		return;
	/* LLC sends nothing of SM's before the network has accepted the routing area update */
	r.pdp_held = g && g->llc_suspended;
	if (r.pdp_held)
		return;
	r.pdp_blocked = false;
	if (osmo_l23_apn_ending()) {
		osmo_timer_setup(&r.pdp, pdp_activate, ms);
		osmo_timer_schedule(&r.pdp, 1, 0);
		return;
	}
	llist_for_each_entry(apn, &ms->gprs.apn_list, list) {
		if (apn->fsm.fi->state != APN_ST_INACTIVE)
			continue;
		osmo_l23_apn_apply(apn);
		osmo_fsm_inst_dispatch(apn->fsm.fi, APN_EV_GMM_ATTACHED, NULL);
		if (modem_sm_smreg_pdp_act_req(ms, apn) < 0 && apn->fsm.fi->state == APN_ST_ACTIVATING) {
			osmo_fsm_inst_dispatch(apn->fsm.fi, APN_EV_RX_SM_ACT_PDP_CTX_REJ, NULL);
			osmo_l23_gprs_pdp_failed(ms, 0);
		}
	}
}

void osmo_l23_gprs_updated(struct osmocom_ms *ms) {
	if (r.pdp_held)
		pdp_activate(ms);
}

void osmo_l23_gprs_pdp_active(struct osmocom_ms *ms) {
	(void)ms;
	r.active_at = now_s();
}

void osmo_l23_gprs_pdp_failed(struct osmocom_ms *ms, uint8_t cause) {
	unsigned long wait;

	if (lasted(r.active_at))
		r.pdp_failures = 0;
	r.active_at = 0;
	if (app_data.modem_state != MODEM_ST_ATTACHED)
		return; /* the next attach activates them */
	switch (cause) {
	case GSM_CAUSE_OPER_DET_BARR:
	case GSM_CAUSE_MISSING_APN:
	case GSM_CAUSE_UNKNOWN_PDP:
	case GSM_CAUSE_AUTH_FAILED:
	case GSM_CAUSE_SERV_OPT_NOTSUPP:
	case GSM_CAUSE_REQ_SERV_OPT_NOTSUB:
	case 50: /* PDP type IPv4 only allowed */
	case 51: /* PDP type IPv6 only allowed */
	case 66: /* requested APN not supported in current RAT and PLMN combination */
		r.pdp_blocked = true;
		r.pdp_blocked_plmn = ms->cellsel.sel_cgi.lai.plmn;
		LOGP(DSM, LOGL_NOTICE, "No PDP context in %s\n", osmo_plmn_name(&r.pdp_blocked_plmn));
		return;
	case GSM_CAUSE_REACT_RQD:
		if (!r.pdp_failures) {
			r.pdp_failures = 1;
			wait = 1;
			break;
		}
		/* fall through */
	default:
		wait = r.pdp_failures < 4 ? PDP_FIRST_WAIT_S << r.pdp_failures : PDP_MAX_WAIT_S;
		if (r.pdp_failures < 4)
			r.pdp_failures++;
		break;
	}
	osmo_timer_setup(&r.pdp, pdp_activate, ms);
	osmo_timer_schedule(&r.pdp, wait, 0);
	LOGP(DSM, LOGL_NOTICE, "Next PDP context activation in %lu s\n", wait);
}

void osmo_l23_gprs_apn_changed(struct osmocom_ms *ms) {
	osmo_l23_apn_end_contexts();
	osmo_timer_del(&r.pdp);
	r.pdp_blocked = false;
	r.pdp_failures = 0;
	pdp_activate(ms);
}

/* ---- GMM's results ---- */

/* Nothing of the packet service is left: the interfaces go down with their APNs. */
static void packet_down(struct osmocom_ms *ms) {
	app_data.modem_state = MODEM_ST_IDLE;
	osmo_timer_del(&r.pdp);
	ms_dispatch_all_apn(ms, APN_EV_GMM_DETACHED, NULL);
	if (lasted(r.active_at))
		r.pdp_failures = 0;
	r.active_at = 0;
}

void osmo_l23_gprs_attached(struct osmocom_ms *ms) {
	app_data.modem_state = MODEM_ST_ATTACHED;
	osmo_timer_del(&r.attach);
	r.attached_at = now_s();
	osmo_l23_gprs_area_attached(ms);
	pdp_activate(ms);
}

void osmo_l23_gprs_attach_failed(struct osmocom_ms *ms, uint8_t cause) {
	packet_down(ms);
	refused(ms, cause);
	osmo_l23_gprs_area_attach_failed(ms, cause);
}

void osmo_l23_gprs_detached(struct osmocom_ms *ms, bool reattach, uint8_t cause) {
	osmo_l23_gprs_keep_identity(ms, entity(ms));
	packet_down(ms);
	if (lasted(r.attached_at))
		r.failures = 0;
	r.attached_at = 0;
	if (reattach) {
		attach_again(ms, 0);
		osmo_l23_gprs_area_detached(ms, 0);
		return;
	}
	switch (cause) {
	case GMM_CAUSE_ILLEGAL_MS:
	case GMM_CAUSE_ILLEGAL_ME:
	case GMM_CAUSE_GPRS_NOTALLOWED:
	case GMM_CAUSE_GPRS_OTHER_NOTALLOWED:
	case GMM_CAUSE_MS_ID_NOT_DERIVED:
	case GMM_CAUSE_IMPL_DETACHED:
	case GMM_CAUSE_PLMN_NOTALLOWED:
	case GMM_CAUSE_LA_NOTALLOWED:
	case GMM_CAUSE_ROAMING_NOTALLOWED:
	case GMM_CAUSE_NO_GPRS_PLMN:
	case GMM_CAUSE_NO_SUIT_CELL_IN_LA:
		refused(ms, cause);
		break;
	default: /* 4.7.4.2.4 */
		wait_t3302(ms);
		break;
	}
	osmo_l23_gprs_area_detached(ms, cause);
}

/* ---- the SIM and the cell ---- */

void osmo_l23_gprs_sim_removed(struct osmocom_ms *ms) {
	osmo_l23_gprs_area_sim_removed(ms);
	if (app_data.modem_state != MODEM_ST_IDLE) {
		/* the request names the entity by its P-TMSI */
		osmo_l23_gprs_keep_identity(ms, entity(ms));
		(void)modem_gmm_gmmreg_detach_req(ms);
	}
	ms->subscr.gprs.rai_valid = false; /* the next card's is read */
	packet_down(ms);
	osmo_timer_del(&r.attach);
	osmo_timer_del(&r.forget_plmn);
	osmo_timer_del(&r.forget_la);
	memset(&r, 0, sizeof(r));
}

void osmo_l23_gprs_cell(struct osmocom_ms *ms) {
	const struct gsm48_sysinfo *si = &ms->cellsel.sel_si;
	struct osmo_routing_area_id area = {.lac = ms->cellsel.sel_cgi.lai, .rac = si->gprs.rac};

	osmo_l23_gprs_area_cell(ms);
	if (!si->si13 || !osmo_rai_cmp(&area, &r.area))
		return;
	r.area = area;
	if (osmo_timer_pending(&r.attach) && !r.any_area_wait) {
		/* TS 24.008 4.7.3.1.5: a new routing area resets the attempt counter */
		osmo_timer_del(&r.attach);
		r.failures = 0;
	}
	modem_gprs_attach_if_needed(ms);
	/* a PDP context refused in the last network only */
	if (r.pdp_blocked)
		pdp_activate(ms);
}
