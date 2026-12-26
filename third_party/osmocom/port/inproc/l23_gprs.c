/* SPDX-License-Identifier: MIT */
/*
 * GPRS inside the mobile app ("both", D64): OsmocomBB's modem app is the packet stack on its
 * own (libosmo-gprs and the glue of osmocom-bb's src/modem: RLC/MAC, LLC, SNDCP, GMM, SM and the
 * GPRS radio resource FSM of grr.c), and the mobile app is the circuit-switched one. This is the
 * glue that runs the first inside the second, on one layer 1 and one cell selection:
 *
 *   start      layer2_open() calls osmo_l23_gprs_start() once the mobile app made its ms: the
 *              stack's entities (as upstream's app_modem.c: l23_app_init() does), the FSM and the
 *              SIM's signals (attached: a GPRS attach; detached: the end of it; the card's answer
 *              to an authentication: on to GMM).
 *   attach     l23_gprs_retry.c decides when the phone attaches and activates its PDP contexts.
 *   the cell   the mobile app's cell selection syncs, selects and keeps the system information;
 *              the packet FSM gets the BCCH and CCCH blocks of the serving cell from in front of
 *              the mobile RR (the LAPDm entities' L3 callback), as RSLms messages in the form
 *              the FSM's own callback takes.
 *   the RACH   both sides request a channel on the CCCH, each with its own request reference
 *              (patches/modem-gprs-in-mobile.patch). Layer 1 tags confirmations by the
 *              transmitted request, so each side receives only its own confirmations.
 *   the PDCH   the packet channel is released when the packet FSM has no transfer left
 *              (osmo_l23_gprs_pdch_release). The app's re-sync of the layer 1 after it, for the
 *              CalypSo layer 1's sake, is not done: the camp never stopped.
 *
 *   the area   l23_gprs_area.c tells the network where the phone is, for calls too where the network
 *              wants both together. l23_gprs_sim.c keeps the identity and the key on the SIM.
 *
 *   calls      one side at a time (class B): a circuit-switched connection ends a packet transfer or
 *              access, tells the network to suspend the packet service, and packets wait until it is
 *              over (patches/mobile-packet-suspend.patch).
 *
 * The VTY: the modem app's APN commands are installed beside the mobile app's, which are
 * the app's own (l23_vty_init is linked to __wrap_l23_vty_init), before the configuration is
 * read.
 */
#include <errno.h>
#include <time.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <l1ctl_proto.h>
#include <siegsm/l23/osmo_l1ctl_inproc.h>
#include <osmocom/bb/common/l1ctl.h>
#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/subscriber.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_rr.h>
#include <osmocom/bb/mobile/vty.h>
#include <osmocom/bb/modem/gmm.h>
#include <osmocom/bb/modem/grr.h>
#include <osmocom/bb/modem/llc.h>
#include <osmocom/bb/modem/modem.h>
#include <osmocom/bb/modem/rlcmac.h>
#include <osmocom/bb/modem/sm.h>
#include <osmocom/bb/modem/sndcp.h>
#include <osmocom/bb/modem/vty.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/signal.h>
#include <osmocom/core/utils.h>
#include <osmocom/gprs/gmm/gmm_ms_fsm.h>
#include <osmocom/gprs/gmm/gmm_private.h>
#include <osmocom/gprs/rlcmac/rlcmac_private.h>
#include <osmocom/gsm/lapdm.h>
#include <osmocom/gsm/gsm48.h>
#include <osmocom/gsm/protocol/gsm_08_58.h>
#include <osmocom/gsm/rsl.h>
#include <osmocom/vty/command.h>
#include <osmocom/vty/vty.h>
#include <siegsm/gsm_l1.h>

#include "l23_gprs_area.h"
#include "l23_apn.h"
#include "l23_gprs_retry.h"
#include "l23_packet_access.h"
#include "l23_packet_carriers.h"
#include "l23_ra_capability.h"
#include <stdio.h>
#include "l23_packet_page.h"

int osmo_l23_gprs_pdch_release(struct osmocom_ms *ms);
int osmo_l23_rr_packet_page(struct osmocom_ms *ms, uint8_t need, uint8_t type);
bool osmo_l23_packet_access_blocked(void);
bool osmo_l23_packet_page(const Packet_Paging_Request_t *req);
void osmo_l23_packet_ta(uint8_t ta);
void osmo_l23_packet_ta_index(uint8_t index, uint8_t tn, bool wide);
/* patches/rlcmac-assignment-in-transfer.patch */
void osmo_l23_packet_param_start(uint32_t start_fn);
void osmo_l23_packet_first_carriers(uint8_t hsn, const uint8_t *alloc, uint8_t len);
int osmo_l23_packet_assignment(uint32_t start_fn, uint8_t slots, bool moves, const Frequency_Parameters_t *freq);
/* patches/rlcmac-channel-quality.patch */
void osmo_l23_packet_quality(uint8_t *c_value, uint8_t *sign_var, uint8_t i_level[8]);
/* patches/mobile-packet-suspend.patch, patches/rlcmac-leave-channel.patch */
void osmo_l23_gprs_circuit_access(struct osmocom_ms *ms);
void osmo_l23_rlcmac_leave_channel(void);
void osmo_l23_gprs_leave_channel(struct osmocom_ms *ms); /* l23_network.c */
/* patches/mobile-transfer-reselection.patch, patches/rlcmac-network-order.patch */
bool osmo_l23_gprs_ready(const struct osmocom_ms *ms);
bool osmo_l23_gprs_cell_change_allowed(void);
void osmo_l23_gprs_leave_cell(struct osmocom_ms *ms);
bool osmo_l23_rlcmac_network_reselects(void);
/* patches/rlcmac-n3102.patch, patches/mobile-deaf-packet-cell.patch */
void osmo_l23_packet_cell_lost(void);
void gsm322_packet_access_failed(struct osmocom_ms *ms);

/* The APN node comes after the mobile app's last one (MODEM_APN_NODE, third_party/osmocom/
 * CMakeLists.txt): both apps' own first node is layer23's last plus one. */
osmo_static_assert(APN_NODE == VBS_NODE + 1, apn_node_after_the_mobile_app_s);
/* The L1CTL transport's (l1ctl_inproc.c, in place of common/l1l2_interface.h). */
int osmo_send_l1(struct osmocom_ms *ms, struct msgb *msg);

static struct osmocom_ms *gprs_ms;
static struct l23_packet_page circuit_page;
static bool circuit_priority;
static lapdm_cb_t rr_rcv[2]; /* the mobile RR's L3 callback, by LAPDm entity */

int osmo_l23_packet_capability(MS_RA_capability_value_t *cap) {
	return l23_packet_capability(gprs_ms, cap);
}

void osmo_l23_packet_quality(uint8_t *c_value, uint8_t *sign_var, uint8_t i_level[8]) {
	struct gsm_l1_pdch_quality q;

	gsm_l1_pdch_quality(&q);
	*c_value = q.c_value;
	*sign_var = q.sign_var;
	memcpy(i_level, q.i_level, sizeof(q.i_level));
}

unsigned int osmo_l23_ra_capability(uint8_t *out, unsigned int size) {
	return gprs_ms ? l23_ra_capability(gprs_ms, out, size) : 0;
}

/* ---- the SIM's signals: upstream's modem_l23_subscr_signal_cb ---- */

/* GMM waits for the card's answer to an authentication it asked for; a circuit-switched
 * authentication's answer is not GMM's. */
static bool gmm_authenticating(const struct osmocom_ms *ms) {
	const struct gprs_gmm_entity *g = g_gmm_ctx ? gprs_gmm_find_gmme_by_imsi(ms->subscr.imsi) : NULL;

	return g && g->auth_ciph.req.ac_ref_nr != 0xff &&
	       g->auth_ciph.req.ac_ref_nr == ms->gmmlayer.ac_ref_nr &&
	       g->ms_fsm.fi->state != GPRS_GMM_MS_ST_NULL &&
	       g->ms_fsm.fi->state != GPRS_GMM_MS_ST_DEREGISTERED;
}

static int subscr_signal(unsigned int subsys, unsigned int signal, void *handler_data,
                         void *signal_data) {
	struct osmobb_l23_subscr_sim_auth_resp_sig_data *auth = signal_data;
	struct osmocom_ms *ms = signal == S_L23_SUBSCR_SIM_AUTH_RESP ? auth->ms : signal_data;

	(void)handler_data;
	OSMO_ASSERT(subsys == SS_L23_SUBSCR);
	if (ms != gprs_ms)
		return 0;
	switch (signal) {
	case S_L23_SUBSCR_SIM_ATTACHED:
		osmo_l23_gprs_area_sim_attached(ms);
		return modem_gprs_attach_if_needed(ms);
	case S_L23_SUBSCR_SIM_DETACHED:
		circuit_priority = false;
		circuit_page.pending = false;
		osmo_l23_gprs_sim_removed(ms);
		return 0;
	case S_L23_SUBSCR_SIM_AUTH_RESP:
		/* a reader answers l23_gprs_sim.c itself, and this is MM's */
		if (GSM_SIM_IS_READER(ms->subscr.sim_type) || !gmm_authenticating(ms))
			return 0;
		return modem_gmm_gmmreg_sim_auth_rsp(ms, auth->sres, ms->subscr.key,
		                                      sizeof(ms->subscr.key));
	}
	return 0;
}

/* ---- the cell's blocks and the RACH confirmations, in front of the mobile RR ---- */

/* The mobile app is on the serving cell's BCCH and CCCH, not on a neighbour's. */
static bool camped(const struct osmocom_ms *ms) {
	const struct gsm322_cellsel *cs = &ms->cellsel;

	return cs->selected && !cs->neighbour && (cs->state == GSM322_C3_CAMPED_NORMALLY ||
	                                          cs->state == GSM322_C7_CAMPED_ANY_CELL);
}

static bool grr_access(const struct osmocom_ms *ms) {
	return ms->grr_fi->state == GRR_ST_PACKET_ACCESS;
}

static bool grr_transfer(const struct osmocom_ms *ms) {
	return ms->grr_fi->state == GRR_ST_PACKET_TRANSFER;
}

/* The attach requests no split CCCH and a zero non-DRX timer. Still
 * protect continuous reception throughout access, transfer, GMM
 * procedures and READY, and while a circuit page awaits release. */
bool osmo_l23_gprs_full_ccch(const struct osmocom_ms *ms) {
	if (ms->grr_fi && (grr_access(ms) || grr_transfer(ms) || circuit_page.pending))
		return true;
	if (!g_gmm_ctx)
		return false;
	const struct gprs_gmm_entity *g;
	llist_for_each_entry(g, &g_gmm_ctx->gmme_list, list) {
		if (gprs_gmm_gmme_ready_timer_running(g) || !g->ms_fsm.fi)
			return true;
		switch (g->ms_fsm.fi->state) {
		case GPRS_GMM_MS_ST_NULL:
		case GPRS_GMM_MS_ST_DEREGISTERED:
		case GPRS_GMM_MS_ST_REGISTERED:
			break;
		default:
			return true;
		}
	}
	return false;
}

/* RLC/MAC's (patches/rlcmac-packet-timing.patch): a new timing advance, at the same power. */
void osmo_l23_packet_ta(uint8_t ta) {
	if (gprs_ms)
		(void)osmo_l1ctl_inproc_pdch_param(gprs_ms, ta, INPROC_POWER_KEEP);
}

/* RLC/MAC's (patches/rlcmac-ta-index.patch): the continuous timing advance, index 0xff for none. */
void osmo_l23_packet_ta_index(uint8_t index, uint8_t tn, bool wide) {
	struct osmo_l1ctl_packet_ptcch ptcch = {.index = index, .tn = tn, .wide = wide};

	if (gprs_ms)
		(void)osmo_l1ctl_inproc_packet_ptcch(gprs_ms, &ptcch);
}

/* RLC/MAC's (patches/rlcmac-assignment-in-transfer.patch): the frame from which the advances, indexes
 * and powers that follow hold, UINT32_MAX for at once. */
void osmo_l23_packet_param_start(uint32_t start_fn) {
	if (gprs_ms)
		(void)osmo_l1ctl_inproc_packet_param_start(gprs_ms, start_fn);
}

/* The packet channel is established, hopping over alloc (len 0: not hopping). */
void osmo_l23_packet_first_carriers(uint8_t hsn, const uint8_t *alloc, uint8_t len) {
	l23_packet_first_carriers(hsn, alloc, len);
}

/* An assignment on the PACCH: slots are all timeslots in use after it (0x80: timeslot 0), moves: no other
 * TBF goes on, freq: NULL when the carriers stay. The TBFs' configurations follow with the same start. */
int osmo_l23_packet_assignment(uint32_t start_fn, uint8_t slots, bool moves, const Frequency_Parameters_t *freq) {
	static struct osmo_l1ctl_packet_assignment a; /* layer23's thread alone */
	const struct gsm322_cellsel *cs = gprs_ms ? &gprs_ms->cellsel : NULL;

	if (!cs)
		return -ENOTCONN;
	/* Layer 1 has one timeslot. */
	if (slots & (slots - 1))
		return -ENOTSUP;
	memset(&a, 0, sizeof(a));
	a.start_fn = start_fn;
	a.moves = moves;
	if (freq) {
		int rc = l23_packet_carriers(&cs->sel_si, cs->sel_arfcn,
		                             g_rlcmac_ctx->si13_available ? &g_rlcmac_ctx->si13ro : NULL, freq, &a);

		if (rc) {
			LOGP(DRR, LOGL_NOTICE, "Packet assignment with unknown carriers (coding %u)\n", freq->UnionType);
			return rc;
		}
	}
	return osmo_l1ctl_inproc_packet_assignment(gprs_ms, &a);
}

/* RLC/MAC's (patches/rlcmac-power-control.patch): the uplink's power parameters. */
void osmo_l23_packet_power(uint8_t alpha, const uint8_t gamma[8]) {
	struct osmo_l1ctl_packet_power p = {.alpha = alpha, .cell_alpha = INPROC_POWER_KEEP};

	memcpy(p.gamma, gamma, sizeof(p.gamma));
	if (gprs_ms)
		(void)osmo_l1ctl_inproc_packet_power(gprs_ms, &p);
}

void osmo_l23_packet_cell_power(uint8_t alpha, uint8_t t_avg_w, uint8_t t_avg_t, uint8_t pb,
                                uint8_t pc_meas_chan, uint8_t n_avg_i) {
	struct osmo_l1ctl_packet_power p = {.alpha = INPROC_POWER_KEEP, .cell_alpha = alpha,
	                                    .t_avg_w = t_avg_w, .t_avg_t = t_avg_t, .pb = pb,
	                                    .pc_meas_chan = pc_meas_chan, .n_avg_i = n_avg_i};

	memset(p.gamma, INPROC_POWER_KEEP, sizeof(p.gamma));
	if (gprs_ms)
		(void)osmo_l1ctl_inproc_packet_power(gprs_ms, &p);
}

static uint32_t page_time_ms(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint32_t)now.tv_sec * 1000u + now.tv_nsec / 1000000u;
}

bool osmo_l23_packet_access_blocked(void) {
	return circuit_priority;
}

bool osmo_l23_packet_page(const Packet_Paging_Request_t *req) {
	if (!gprs_ms)
		return false;
	bool matched = grr_transfer(gprs_ms) && gprs_ms->rrlayer.state == GSM48_RR_ST_IDLE &&
	               page_record(&circuit_page, gprs_ms, req, page_time_ms());
#ifdef SIEGSM_DEBUG
	printf("telephony: PACCH match=%u transfer=%u rr_idle=%u camp=%u lai=%u count=%u\n",
	       matched, grr_transfer(gprs_ms), gprs_ms->rrlayer.state == GSM48_RR_ST_IDLE,
	       camped(gprs_ms), !osmo_lai_cmp(&gprs_ms->subscr.lai, &gprs_ms->cellsel.sel_cgi.lai),
	       req->Count_Repeated_Page_info);
#endif
	if (matched) {
		circuit_priority = true;
		LOGP(DRR, LOGL_NOTICE, "PACCH circuit page pending, channel %u\n", circuit_page.need);
	} else
		LOGP(DRR, LOGL_DEBUG, "No matching idle circuit subscriber for PACCH page\n");
	return matched;
}

/* RR is about to request a channel. RLC/MAC keeps its frames, and rsl_tap() lets it go on. */
void osmo_l23_gprs_circuit_access(struct osmocom_ms *ms) {
	if (ms != gprs_ms)
		return;
	circuit_priority = true;
	osmo_l23_gprs_leave_channel(ms);
}

/* The user looks for another network. */
void osmo_l23_gprs_leave_channel(struct osmocom_ms *ms) {
	if (ms != gprs_ms)
		return;
	if (grr_transfer(ms))
		osmo_l23_rlcmac_leave_channel();
	else if (grr_access(ms))
		osmo_fsm_inst_state_chg(ms->grr_fi, GRR_ST_PACKET_NOT_READY, 0, 0);
}

bool osmo_l23_gprs_ready(const struct osmocom_ms *ms) {
	const struct gprs_gmm_entity *g;

	if (ms != gprs_ms || !g_gmm_ctx)
		return false;
	llist_for_each_entry(g, &g_gmm_ctx->gmme_list, list)
		if (gprs_gmm_gmme_ready_timer_running(g))
			return true;
	return false;
}

bool osmo_l23_gprs_cell_change_allowed(void) {
	return !osmo_l23_rlcmac_network_reselects();
}

/* GSM322 goes to another cell. The LLC frames waiting go on there. */
void osmo_l23_gprs_leave_cell(struct osmocom_ms *ms) {
	if (ms == gprs_ms && grr_transfer(ms))
		osmo_l23_rlcmac_leave_channel();
}

/* RLC/MAC's transfers fail in this cell (N3102): another one, if there is one, also when the network
 * orders the reselections itself (TS 45.008 10.1.3.1). What waits is sent there, or here again. */
void osmo_l23_packet_cell_lost(void) {
	if (!gprs_ms)
		return;
	LOGP(DRR, LOGL_NOTICE, "The packet transfers fail in this cell\n");
	osmo_l23_gprs_leave_cell(gprs_ms);
	gsm322_packet_access_failed(gprs_ms);
}

/* A copy of an RSLms message to the packet FSM's callback (modem_grr_rslms_cb), which frees it. */
static void to_grr(struct osmocom_ms *ms, struct msgb *msg, struct lapdm_entity *le) {
	size_t len = msgb_l2len(msg);
	struct msgb *copy;

	if ((((const struct abis_rsl_common_hdr *)msgb_l2(msg))->msg_discr & 0xfe) == ABIS_RSL_MDISC_COM_CHAN &&
	    len < sizeof(struct abis_rsl_cchan_hdr) + 1 + sizeof(struct gsm48_req_ref)) {
		/* A RACH confirmation: LAPDm pushes room for the common channel header and the
		 * request reference, but the reference starts at the header's first data octet, so
		 * its last octet lies past the length. */
		len = sizeof(struct abis_rsl_cchan_hdr) + 1 + sizeof(struct gsm48_req_ref);
	}
	copy = msgb_alloc(len, "grr rslms");
	if (!copy)
		return;
	memcpy(msgb_put(copy, len), msgb_l2(msg), len);
	copy->l2h = copy->data;
	modem_grr_rslms_cb(copy, le, ms);
}

static int rsl_tap(struct msgb *msg, struct lapdm_entity *le, void *ctx) {
	struct osmocom_ms *ms = ctx;
	const struct abis_rsl_rll_hdr *rllh = msgb_l2(msg);
	unsigned int entity = le == &ms->lapdm_channel.lapdm_dcch ? 0u : 1u;
	bool cell_block = false;

	if ((rllh->c.msg_discr & 0xfe) == ABIS_RSL_MDISC_COM_CHAN) {
		if (rllh->c.msg_type == RSL_MT_CHAN_CONF && msg->cb[INPROC_RACH_CB] == INPROC_PACKET_RACH) {
			if (grr_access(ms))
				to_grr(ms, msg, le);
			msgb_free(msg);
			return 0;
		}
	} else if ((rllh->c.msg_discr & 0xfe) == ABIS_RSL_MDISC_RLL &&
	           rllh->c.msg_type == RSL_MT_UNIT_DATA_IND && camped(ms) && !grr_transfer(ms) &&
	           (rllh->chan_nr == RSL_CHAN_BCCH || rllh->chan_nr == RSL_CHAN_PCH_AGCH)) {
		cell_block = true;
	}
	/* Keep GRR in PACKET_NOT_READY until RR has handled the page.
	 * The first BCCH after circuit release resumes queued LLC traffic. */
	if (cell_block && !circuit_page.pending && ms->rrlayer.state == GSM48_RR_ST_IDLE)
		circuit_priority = false;
	if (cell_block && !circuit_priority)
		to_grr(ms, msg, le);
	int rc = rr_rcv[entity](msg, le, ctx);
	if (cell_block)
		osmo_l23_gprs_cell(ms);
	/* The first serving block after PDCH also may carry a normal page.
	 * Process that first, then answer the saved page only if still idle. */
	if (ms->rrlayer.state != GSM48_RR_ST_IDLE && circuit_page.pending) {
		LOGP(DRR, LOGL_NOTICE, "Discarding PACCH circuit page, RR already active\n");
		circuit_page.pending = false;
	}
	if (cell_block && circuit_page.pending && !grr_access(ms) && !grr_transfer(ms)) {
		uint32_t now = page_time_ms();
		if (!page_take(&circuit_page, ms, now)) {
			LOGP(DRR, LOGL_NOTICE, "Stale PACCH circuit page at %u ms\n",
			     (unsigned)(now - circuit_page.received));
			return rc;
		}
		int page_rc = osmo_l23_rr_packet_page(ms, circuit_page.need, circuit_page.mi.type);
#ifdef SIEGSM_DEBUG
		printf("telephony: PACCH RR result %d age %u ms\n", page_rc, (unsigned)(now - circuit_page.received));
#endif
		if (page_rc < 0)
			LOGP(DRR, LOGL_NOTICE, "RR rejected PACCH circuit page after PDCH release: %d\n", page_rc);
		else
			LOGP(DRR, LOGL_NOTICE, "Answering PACCH circuit page after PDCH release\n");
	}
	return rc;
}

/* In place of the app's modem_sync_to_cell() in grr.c: the layer stays where the cell selection
 * put it, only the packet channel goes. */
int osmo_l23_gprs_pdch_release(struct osmocom_ms *ms) {
	struct msgb *msg = msgb_alloc_headroom(16, 4, "grr pdch rel");
	struct l1ctl_info_ul *ul;
	struct l1ctl_hdr *h;

	if (!msg)
		return -ENOMEM;
	h = (struct l1ctl_hdr *)msgb_put(msg, sizeof(*h));
	memset(h, 0, sizeof(*h));
	h->msg_type = L1CTL_DM_REL_REQ;
	ul = (struct l1ctl_info_ul *)msgb_put(msg, sizeof(*ul));
	ul->chan_nr = RSL_CHAN_OSMO_PDCH; /* the timeslot does not matter to the bridge */
	osmo_l23_gprs_area_sent(ms);
	LOGP(DRR, LOGL_INFO, "Tx Packet channel Rel Req\n");
	return osmo_send_l1(ms, msg);
}

/* ---- the VTY ---- */

int __real_l23_vty_init(int (*config_write_ms_node_cb)(struct vty *),
                        osmo_signal_cbfn *l23_vty_signal_cb);

/* After the mobile app's l23_vty_init() made its nodes (the ms node the APN commands go into)
 * and before the configuration is read: the modem app's APN commands and their node
 * (modem_vty_apn_init(), the patch). */
int __wrap_l23_vty_init(int (*config_write_ms_node_cb)(struct vty *),
                        osmo_signal_cbfn *l23_vty_signal_cb) {
	int rc = __real_l23_vty_init(config_write_ms_node_cb, l23_vty_signal_cb);

	return rc < 0 ? rc : modem_vty_apn_init();
}

/* ---- the start, from layer2_open() ---- */

static int stack_init(struct osmocom_ms *ms) {
	int rc;

	if ((rc = modem_rlcmac_init(ms)))
		return rc;
	if ((rc = modem_llc_init(ms, NULL)))
		return rc;
	if ((rc = modem_sndcp_init(ms)))
		return rc;
	if ((rc = modem_gmm_init(ms)))
		return rc;
	if ((rc = modem_sm_init(ms)))
		return rc;
	ms->grr_fi = osmo_fsm_inst_alloc(&grr_fsm_def, NULL, ms, LOGL_DEBUG, ms->name);
	if (!ms->grr_fi)
		return -EIO;
	return 0;
}

void osmo_l23_gprs_start(struct osmocom_ms *ms) {
	int rc;

	if (gprs_ms && gprs_ms != ms)
		return;
	if (!gprs_ms) {
		app_data.ms = ms;
		rc = stack_init(ms);
		if (rc != 0) {
			LOGP(DGMM, LOGL_FATAL, "The GPRS stack did not start: %d\n", rc);
			return;
		}
		osmo_signal_register_handler(SS_L23_SUBSCR, &subscr_signal, NULL);
		gprs_ms = ms;
		osmo_l23_apn_init();
	}
	/* In front of the mobile RR: the LAPDm channel was made anew before this open. */
	rr_rcv[0] = ms->lapdm_channel.lapdm_dcch.l3_cb;
	rr_rcv[1] = ms->lapdm_channel.lapdm_acch.l3_cb;
	lapdm_channel_set_l3(&ms->lapdm_channel, &rsl_tap, ms);
}
