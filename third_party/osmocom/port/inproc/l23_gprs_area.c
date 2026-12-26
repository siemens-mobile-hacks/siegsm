/* SPDX-License-Identifier: MIT */
/*
 * Where the phone is registered. l23_gprs_retry.c attaches it; from then on, this tells the network
 * where it is (TS 24.008 4.7.5, TS 23.060 6.9), as the stock does (FW89's doc/hw/gsm-layer3.md):
 *
 *   another routing area   a routing area update, with the foreign TLLI
 *   another cell of it     an LLC frame, but only from a phone that is READY or waits for an answer
 *   T3312                  a periodic update
 *
 *   after a call           an update, when the network did not resume the packet service itself
 *
 * An update that cannot start now (a call, no normal service, a forbidden area) is due until it can.
 *
 * In network mode I one procedure registers the phone for calls as well: a combined attach or update
 * instead of MM's own location updating. MM asks before each of those (osmo_l23_gprs_updates_mm()) and
 * hears how it ended by one of gsm48_mm.c's siegsm_mm_gprs_ functions. It never waits longer than
 * MM_WAIT_S: the stock lets GMM go through all its attempts first, which takes minutes, and here a
 * packet channel that does not work must not cost the calls.
 */
#include <string.h>

#include <siegsm/gsm_l1.h>
#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/settings.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/bb/mobile/gsm48_rr.h>
#include <osmocom/bb/modem/modem.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/utils.h>
#include <osmocom/gprs/gmm/gmm_ms_fsm.h>
#include <osmocom/gprs/gmm/gmm_private.h>
#include <osmocom/gprs/sm/sm_private.h>
#include <osmocom/gsm/gsm23003.h>
#include <osmocom/gsm/gsm48.h>
#include <osmocom/gsm/protocol/gsm_04_08_gprs.h>

#include "l23_gprs_area.h"
#include "l23_gprs_retry.h"
#include "l23_gprs_sim.h"
#include "siegsm_plmn.h"

#define MM_WAIT_S    30u
#define SI13_WAIT_S  3u /* it comes every 1.9 s at the latest */
#define T3302_S      720u
#define T3311_S      15u
#define DETACH_MS    300u
#define ATTACHED_COMBINED 3 /* TS 24.008 10.5.5.1 */
#define UPDATED_COMBINED  1 /* 10.5.5.17 */

/* gsm48_mm.c's (patches/mobile-combined-update.patch) */
void siegsm_mm_gprs_updated(struct osmocom_ms *ms, const struct osmo_location_area_id *lai,
                            const struct osmo_mobile_identity *mi);
void siegsm_mm_gprs_refused(struct osmocom_ms *ms, uint8_t cause);
void siegsm_mm_gprs_update_due(struct osmocom_ms *ms, bool lost);
void siegsm_mm_gprs_detached(struct osmocom_ms *ms);
/* gsm48_rr.c's (patches/mobile-packet-suspend.patch) */
bool osmo_l23_gprs_suspend(struct osmocom_ms *ms, uint8_t request[11]);
void osmo_l23_gprs_circuit_over(struct osmocom_ms *ms, bool resumed);
void osmo_l23_rlcmac_new_cell(void);

static struct {
	struct osmocom_ms *ms;
	struct osmo_routing_area_id area; /* the serving cell's, last seen */
	uint16_t cell;
	bool combined;    /* the phone is registered for calls through GMM */
	bool due;         /* a routing area update waits until it may start */
	bool periodic;    /* and it is a periodic one */
	bool cell_retry;  /* the network wants no other attempt in this cell */
	bool congested;   /* nor before T3346 */
	bool detaching;
	bool suspended;   /* the network was told so for a circuit-switched connection */
	enum { MM_SERVED, MM_WAITS_FOR_SI13, MM_WAITS_FOR_GMM } mm;
	struct osmo_timer_list timer; /* MM's wait, or the combined detach's end */
	bool no_si13;     /* waited for in vain in this cell */
	bool alone;       /* no combined procedure in this area: one failed */
	bool again;       /* T3311 runs for MM only */
} a;

static struct gprs_gmm_entity *entity(const struct osmocom_ms *ms) {
	return g_gmm_ctx ? gprs_gmm_find_gmme_by_imsi(ms->subscr.imsi) : NULL;
}

static uint32_t gmm_state(const struct gprs_gmm_entity *g) {
	return g ? g->ms_fsm.fi->state : GPRS_GMM_MS_ST_DEREGISTERED;
}

static bool registered(const struct gprs_gmm_entity *g) {
	return gmm_state(g) == GPRS_GMM_MS_ST_REGISTERED || gmm_state(g) == GPRS_GMM_MS_ST_RAU_INITIATED;
}

static struct osmo_routing_area_id serving_area(const struct osmocom_ms *ms) {
	return (struct osmo_routing_area_id){.lac = ms->cellsel.sel_cgi.lai,
	                                     .rac = ms->cellsel.sel_si.gprs.rac};
}

static bool registered_here(const struct osmocom_ms *ms, const struct gprs_gmm_entity *g) {
	struct osmo_routing_area_id area = serving_area(ms);
	struct gprs_ra_id ra;

	osmo_rai_to_gprs(&ra, &area);
	return gsm48_ra_equal(&ra, &g->ra);
}

/* Normal service with packet data, and no connection of the circuit-switched side. */
static bool service(struct osmocom_ms *ms) {
	const struct gsm322_cellsel *cs = &ms->cellsel;

	return cs->selected && !cs->neighbour && cs->state == GSM322_C3_CAMPED_NORMALLY && cs->sel_si.si13 &&
	       ms->rrlayer.state == GSM48_RR_ST_IDLE && !ms->settings.no_lupd && gsm_l1_transmit_on() &&
	       osmo_l23_gprs_allowed(ms);
}

static bool mode_1(const struct osmocom_ms *ms) {
	return ms->cellsel.sel_si.si13 && ms->cellsel.sel_si.gprs.nmo == 0;
}

static bool mm_updated(const struct osmocom_ms *ms) {
	return ms->subscr.ustate == GSM_SIM_U1_UPDATED && ms->subscr.imsi_attached &&
	       !osmo_lai_cmp(&ms->subscr.lai, &ms->cellsel.sel_cgi.lai);
}

/* The identity and the update status, for the next attach and on the SIM. */
static void store(struct osmocom_ms *ms, const struct gprs_gmm_entity *g, uint8_t gu_state) {
	ms->subscr.gprs.gu_state = gu_state;
	osmo_l23_gprs_keep_identity(ms, g);
	osmo_l23_gprs_sim_store(ms);
}

/* ---- MM ---- */

static void mm_served(void) {
	struct gprs_gmm_entity *g = a.again && a.ms ? entity(a.ms) : NULL;

	if (g)
		gprs_gmm_gmme_t3311_stop(g);
	a.again = false;
	a.mm = MM_SERVED;
	osmo_timer_del(&a.timer);
}

static void mm_waited(void *data) {
	struct osmocom_ms *ms = data;

	if (a.detaching) {
		a.detaching = false;
		siegsm_mm_gprs_detached(ms);
		return;
	}
	if (a.mm == MM_WAITS_FOR_SI13)
		a.no_si13 = true;
	else
		a.alone = true;
	mm_served();
	LOGP(DGMM, LOGL_NOTICE, "MM updates its location itself\n");
	siegsm_mm_gprs_update_due(ms, false);
}

static void mm_waits(struct osmocom_ms *ms, int what, unsigned seconds) {
	a.mm = what;
	osmo_timer_setup(&a.timer, mm_waited, ms);
	osmo_timer_schedule(&a.timer, seconds, 0);
}

/* MM's turn: GMM will not register the phone for calls in this area. lost: it was registered. */
static void mm_alone(struct osmocom_ms *ms, bool lost) {
	bool waits = a.mm != MM_SERVED;

	a.alone = true;
	a.combined = false;
	mm_served();
	if (waits || lost)
		siegsm_mm_gprs_update_due(ms, lost);
}

/* A combined procedure was refused with a cause that is MM's too (4.7.3.2.4, 4.7.5.2.4). */
static bool mm_refused(struct osmocom_ms *ms, uint8_t cause) {
	switch (cause) {
	case GMM_CAUSE_GPRS_OTHER_NOTALLOWED:
		cause = GMM_CAUSE_ILLEGAL_MS; /* MM has no 8: neither GPRS nor other services */
		break;
	case GMM_CAUSE_IMSI_UNKNOWN:
	case GMM_CAUSE_ILLEGAL_MS:
	case GMM_CAUSE_ILLEGAL_ME:
	case GMM_CAUSE_PLMN_NOTALLOWED:
	case GMM_CAUSE_LA_NOTALLOWED:
	case GMM_CAUSE_ROAMING_NOTALLOWED:
	case GMM_CAUSE_NO_SUIT_CELL_IN_LA:
		break;
	default:
		return false;
	}
	a.combined = false;
	mm_served();
	siegsm_mm_gprs_refused(ms, cause);
	return true;
}

bool osmo_l23_gprs_updates_mm(struct osmocom_ms *ms, bool periodic) {
	const struct gsm48_sysinfo *si = &ms->cellsel.sel_si;
	const struct gprs_gmm_entity *g = entity(ms);

	if (periodic)
		return a.combined && mode_1(ms) && registered(g) && registered_here(ms, g) &&
		       ms->subscr.gprs.gu_state == GSM_SIM_GU1_UPDATED;
	mm_served();
	if (!si->gprs.supported || !osmo_l23_gprs_allowed(ms) || !gsm_l1_transmit_on())
		return false;
	if (!si->si13) {
		if (a.no_si13 && a.cell == ms->cellsel.sel_cgi.cell_identity)
			return false;
		a.no_si13 = false;
		a.cell = ms->cellsel.sel_cgi.cell_identity;
		mm_waits(ms, MM_WAITS_FOR_SI13, SI13_WAIT_S);
		return true;
	}
	struct osmo_routing_area_id area = serving_area(ms);
	if (!mode_1(ms) || (a.alone && !osmo_rai_cmp(&area, &a.area)) ||
	    (!registered(g) && osmo_l23_gprs_attach_waits()))
		return false;
	mm_waits(ms, MM_WAITS_FOR_GMM, MM_WAIT_S);
	return true;
}

/* ---- the requests ---- */

enum osmo_gprs_gmm_attach_type osmo_l23_gprs_attach_type(const struct osmocom_ms *ms) {
	return mode_1(ms) && !a.alone && ms->rrlayer.state == GSM48_RR_ST_IDLE && !mm_updated(ms) ?
	       OSMO_GPRS_GMM_ATTACH_TYPE_COMBINED : OSMO_GPRS_GMM_ATTACH_TYPE_GPRS;
}

int osmo_l23_gmm_rau_type(struct gprs_gmm_entity *g, int type) {
	struct osmocom_ms *ms = a.ms;

	if (!ms)
		return type;
	if (!service(ms)) {
		a.periodic = type == GPRS_GMM_UPD_TYPE_PERIODIC && (!a.due || a.periodic);
		a.due = true;
		return -1;
	}
	a.due = a.cell_retry = a.congested = a.again = false;
	if (mode_1(ms) && !a.alone) {
		if (type == GPRS_GMM_UPD_TYPE_PERIODIC && (a.combined || mm_updated(ms)))
			return type;
		return a.combined ? GPRS_GMM_UPD_TYPE_COMBINED_RA_LA : GPRS_GMM_UPD_TYPE_COMBINED_RA_LA_IMSI;
	}
	return type == GPRS_GMM_UPD_TYPE_PERIODIC ? type : GPRS_GMM_UPD_TYPE_RA;
}

void osmo_l23_gmm_request(struct gprs_gmm_entity *g, uint8_t *pdp_status) {
	const struct gprs_sm_ms *sm;

	g->cksn = osmo_l23_gprs_sim_cksn();
	g->no_tmsi = a.ms && a.ms->subscr.tmsi == GSM_RESERVED_TMSI;
	if (!pdp_status || !g_sm_ctx)
		return;
	llist_for_each_entry(sm, &g_sm_ctx->ms_list, list) {
		for (unsigned nsapi = 5; nsapi < ARRAY_SIZE(sm->pdp); nsapi++) {
			if (sm->pdp[nsapi] && sm->pdp[nsapi]->ms_fsm.fi->state != GPRS_SM_MS_ST_PDP_INACTIVE)
				pdp_status[nsapi / 8] |= 1 << nsapi % 8;
		}
	}
}

/* ---- the results ---- */

/* An accepted attach or update. asked: it was a combined one, which registered: MM as well. */
static void accepted(struct osmocom_ms *ms, struct gprs_gmm_entity *g, bool asked, bool combined) {
	struct osmo_routing_area_id area;

	gprs_rai_to_osmo(&area, &g->ra);
	a.cell_retry = a.congested = false;
	store(ms, g, GSM_SIM_GU1_UPDATED);
	(void)gsm322_del_forbidden_la(ms, &area.lac);
	siegsm_set_equivalents(ms, &area.lac.plmn, g->accept.plmns, g->accept.plmns_len);
	if (combined) {
		a.combined = true;
		mm_served();
		siegsm_mm_gprs_updated(ms, &area.lac, g->accept.mi_present ? &g->accept.mi : NULL);
	} else if (asked) {
		if (g->accept.cause == GMM_CAUSE_IMSI_UNKNOWN) {
			a.alone = true;
			(void)mm_refused(ms, g->accept.cause);
		} else if (a.mm == MM_WAITS_FOR_GMM) {
			a.combined = false;
			gprs_gmm_gmme_t3311_start(g, T3311_S);
			a.again = true;
		} else {
			mm_alone(ms, true);
		}
	}
}

void osmo_l23_gprs_area_attached(struct osmocom_ms *ms) {
	struct gprs_gmm_entity *g = entity(ms);

	if (!g)
		return;
	a.due = false;
	a.combined = false;
	accepted(ms, g, g->ms_fsm.attach.type == OSMO_GPRS_GMM_ATTACH_TYPE_COMBINED,
	         g->accept.result == ATTACHED_COMBINED);
}

void osmo_l23_gprs_area_attach_failed(struct osmocom_ms *ms, uint8_t cause) {
	bool asked = a.mm == MM_WAITS_FOR_GMM;

	a.combined = false;
	osmo_l23_gprs_sim_store(ms);
	if (asked && !mm_refused(ms, cause))
		mm_alone(ms, false);
}

void osmo_l23_gprs_area_detached(struct osmocom_ms *ms, uint8_t cause) {
	bool was = a.combined;

	a.combined = a.due = false;
	osmo_l23_gprs_sim_store(ms);
	if (!was && a.mm != MM_WAITS_FOR_GMM)
		return;
	if (!mm_refused(ms, cause) && cause == GMM_CAUSE_IMPL_DETACHED)
		siegsm_mm_gprs_update_due(ms, true);
}

static bool combined_type(int type) {
	return type == GPRS_GMM_UPD_TYPE_COMBINED_RA_LA || type == GPRS_GMM_UPD_TYPE_COMBINED_RA_LA_IMSI;
}

void osmo_l23_gmm_event(struct gprs_gmm_entity *g, enum gprs_gmm_app_event event, uint8_t cause) {
	struct osmocom_ms *ms = a.ms;
	bool asked = combined_type(g->ms_fsm.rau.type);

	if (!ms)
		return;
	switch (event) {
	case GPRS_GMM_APP_RAU_ACCEPTED:
		accepted(ms, g, asked, g->accept.result == UPDATED_COMBINED);
		osmo_l23_gprs_updated(ms);
		break;
	case GPRS_GMM_APP_RAU_FAILED:
		a.congested = cause == GMM_CAUSE_CONGESTION && g->t3346;
		a.cell_retry = cause >= 48 && cause <= 63; /* 10.5.5.14: retry upon entry into a new cell */
		break;
	case GPRS_GMM_APP_RAU_GIVEN_UP:
		store(ms, g, GSM_SIM_GU2_NOT_UPDATED);
		if (cause)
			siegsm_set_equivalents(ms, NULL, NULL, 0);
		if (asked || a.combined)
			mm_alone(ms, a.combined);
		break;
	case GPRS_GMM_APP_RAU_REFUSED:
		store(ms, g, GSM_SIM_GU3_ROAMING_NA);
		osmo_l23_gprs_forbid_area(ms);
		if (cause != GMM_CAUSE_NO_SUIT_CELL_IN_LA)
			siegsm_set_equivalents(ms, NULL, NULL, 0);
		if (asked || a.combined)
			(void)mm_refused(ms, cause);
		break;
	case GPRS_GMM_APP_IDENTITY:
		store(ms, g, ms->subscr.gprs.gu_state);
		break;
	case GPRS_GMM_APP_IMSI_DETACHED:
		a.combined = false;
		if (cause != GMM_CAUSE_IMSI_UNKNOWN || !mm_refused(ms, cause))
			siegsm_mm_gprs_update_due(ms, true);
		break;
	}
}

/* ---- the cell ---- */

static void area_left(struct osmocom_ms *ms, struct gprs_gmm_entity *g) {
	if (registered(g) && !registered_here(ms, g)) {
		const struct osmo_plmn_id *plmn = &ms->cellsel.sel_cgi.lai.plmn;
		if (g->ra.mcc != plmn->mcc || g->ra.mnc != plmn->mnc)
			g->t3302 = T3302_S; /* the other network's value */
		store(ms, g, GSM_SIM_GU2_NOT_UPDATED);
	}
	gprs_gmm_gmme_new_area(g);
}

void osmo_l23_gprs_area_cell(struct osmocom_ms *ms) {
	struct osmo_routing_area_id area = serving_area(ms);
	uint16_t cell = ms->cellsel.sel_cgi.cell_identity;
	struct gprs_gmm_entity *g = entity(ms);
	bool new_area, new_cell;

	if (!ms->cellsel.sel_si.si13)
		return;
	new_area = osmo_rai_cmp(&area, &a.area) != 0;
	new_cell = new_area || cell != a.cell;
	a.area = area;
	a.cell = cell;
	if (new_cell) {
		a.no_si13 = false;
		osmo_l23_rlcmac_new_cell();
	}
	if (new_area)
		a.alone = false;
	if (a.combined && !mode_1(ms)) {
		/* TS 24.008 4.4.4: nobody updates the location for MM any longer */
		a.combined = false;
		siegsm_mm_gprs_update_due(ms, true);
	}
	if (a.mm == MM_WAITS_FOR_SI13) {
		mm_served();
		siegsm_mm_gprs_update_due(ms, false);
	}
	switch (gmm_state(g)) {
	case GPRS_GMM_MS_ST_REGISTERED:
		if (new_area && !registered_here(ms, g)) {
			area_left(ms, g);
		} else if (new_cell && !a.congested &&
		           (!registered_here(ms, g) || a.cell_retry ||
		            ms->subscr.gprs.gu_state != GSM_SIM_GU1_UPDATED)) {
			gprs_gmm_ms_fsm_ctx_request_rau(&g->ms_fsm, GPRS_GMM_UPD_TYPE_RA);
		} else if (new_cell) {
			gprs_gmm_gmme_new_cell(g);
		} else if (a.due && service(ms)) {
			gprs_gmm_ms_fsm_ctx_request_rau(&g->ms_fsm, a.periodic ? GPRS_GMM_UPD_TYPE_PERIODIC :
			                                                         GPRS_GMM_UPD_TYPE_RA);
		} else if (a.mm == MM_WAITS_FOR_GMM && !osmo_timer_pending(&g->t3311) && service(ms)) {
			gprs_gmm_ms_fsm_ctx_request_rau(&g->ms_fsm, GPRS_GMM_UPD_TYPE_RA);
		}
		break;
	case GPRS_GMM_MS_ST_RAU_INITIATED:
	case GPRS_GMM_MS_ST_REGISTERED_INITIATED:
		if (new_area)
			area_left(ms, g);
		else if (new_cell)
			gprs_gmm_gmme_new_cell(g);
		break;
	default:
		if (a.mm == MM_WAITS_FOR_GMM)
			(void)modem_gprs_attach_if_needed(ms);
		break;
	}
}

/* ---- a circuit-switched connection ---- */

/* TS 44.018 10.5.2.47, chosen as the stock does */
static uint8_t suspension_cause(const struct osmocom_ms *ms) {
	const struct gsm48_mm_conn *conn;

	switch (ms->rrlayer.est_cause) {
	case RR_EST_CAUSE_LOC_UPD:
		return 1;
	case RR_EST_CAUSE_OTHER_SDCCH:
		llist_for_each_entry(conn, &ms->mmlayer.mm_conn, list) {
			if (conn->protocol == GSM48_PDISC_SMS)
				return 2;
		}
		return 3;
	case RR_EST_CAUSE_ANS_PAG_ANY:
	case RR_EST_CAUSE_ANS_PAG_SDCCH:
	case RR_EST_CAUSE_ANS_PAG_TCH_F:
	case RR_EST_CAUSE_ANS_PAG_TCH_ANY:
		return 5;
	default:
		return 0;
	}
}

bool osmo_l23_gprs_suspend(struct osmocom_ms *ms, uint8_t request[11]) {
	const struct gprs_gmm_entity *g = entity(ms);

	a.suspended = registered(g);
	if (!a.suspended)
		return false;
	osmo_store32be(g->tlli, request);
	gsm48_encode_ra((struct gsm48_ra_id *)(request + 4), &g->ra);
	request[10] = suspension_cause(ms);
	return true;
}

void osmo_l23_gprs_circuit_over(struct osmocom_ms *ms, bool resumed) {
	(void)ms;
	if (a.suspended && !resumed) {
		a.due = true;
		a.periodic = false;
	}
	a.suspended = false;
}

/* ---- the SIM and the detach ---- */

void osmo_l23_gprs_area_sim_attached(struct osmocom_ms *ms) {
	mm_served();
	memset(&a, 0, sizeof(a));
	a.ms = ms;
	osmo_l23_gprs_sim_attached(ms);
}

bool osmo_l23_gprs_detaches_mm(struct osmocom_ms *ms) {
	return a.detaching || (a.combined && registered(entity(ms)) && service(ms));
}

enum osmo_gprs_gmm_detach_ms_type osmo_l23_gprs_detach_type(void) {
	return a.detaching ? OSMO_GPRS_GMM_DETACH_MS_TYPE_COMBINED : OSMO_GPRS_GMM_DETACH_MS_TYPE_GPRS;
}

void osmo_l23_gprs_area_sim_removed(struct osmocom_ms *ms) {
	bool detaching = osmo_l23_gprs_detaches_mm(ms);

	osmo_l23_gprs_sim_store(ms);
	mm_served();
	memset(&a, 0, sizeof(a));
	a.detaching = detaching;
}

void osmo_l23_gprs_area_sent(struct osmocom_ms *ms) {
	if (!a.detaching)
		return;
	osmo_timer_setup(&a.timer, mm_waited, ms);
	osmo_timer_schedule(&a.timer, 0, DETACH_MS * 1000);
}
