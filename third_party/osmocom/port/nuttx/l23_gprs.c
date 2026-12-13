/* SPDX-License-Identifier: MIT */
/*
 * GPRS inside the mobile app ("both", D64): OsmocomBB's modem app is the packet stack on its
 * own (libosmo-gprs and the glue of osmocom-bb's src/modem: RLC/MAC, LLC, SNDCP, GMM, SM and the
 * GPRS radio resource FSM of grr.c), and the mobile app is the circuit-switched one. This is the
 * glue that runs the first inside the second, on one layer 1 and one cell selection:
 *
 *   start      layer2_open() calls osmo_l23_gprs_start() once the mobile app made its ms: the
 *              stack's entities (as upstream's app_modem.c: l23_app_init() does), the FSM and the
 *              SIM's signals (attached: a GPRS attach; the card's answer to an authentication:
 *              on to GMM).
 *   the cell   the mobile app's cell selection syncs, selects and keeps the system information;
 *              the packet FSM gets the BCCH and CCCH blocks of the serving cell from in front of
 *              the mobile RR (the LAPDm entities' L3 callback), as RSLms messages in the form
 *              the FSM's own callback takes.
 *   the RACH   both sides request a channel on the CCCH, each with its own request reference
 *              (patches/modem-gprs-in-mobile.patch). The layer confirms each burst without
 *              saying whose it was, so the requests are counted (osmo_l23_l1ctl_tx_hook) and a
 *              confirmation goes to the side that asked, to both when both are asking. A packet
 *              access's request that layer 1 dropped (the packet channel ended the access) is
 *              told apart by the transport (osmo_l23_rach_dropped).
 *   the PDCH   the packet channel is released when the packet FSM has no transfer left
 *              (osmo_l23_gprs_pdch_release). The app's re-sync of the layer 1 after it, for the
 *              CalypSo layer 1's sake, is not done: the camp never stopped.
 *
 * Not done: a cell reselection is not told to GMM (no routing area update); a transfer cut by
 * a dedicated channel or by a cell change ends by its timers.
 *
 * The VTY: the modem app's APN commands are installed beside the mobile app's, which are
 * the app's own (l23_vty_init is linked to __wrap_l23_vty_init), before the configuration is
 * read.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <l1ctl_proto.h>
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
#include <osmocom/gsm/lapdm.h>
#include <osmocom/gsm/gsm48.h>
#include <osmocom/gsm/protocol/gsm_08_58.h>
#include <osmocom/gsm/rsl.h>
#include <osmocom/vty/command.h>
#include <osmocom/vty/vty.h>

int osmo_l23_gprs_pdch_release(struct osmocom_ms *ms);

/* The APN node comes after the mobile app's last one (MODEM_APN_NODE, third_party/osmocom/
 * CMakeLists.txt): both apps' own first node is layer23's last plus one. */
osmo_static_assert(APN_NODE == VBS_NODE + 1, apn_node_after_the_mobile_app_s);
/* The L1CTL transport's (l1ctl_inproc.c, in place of common/l1l2_interface.h). */
int osmo_send_l1(struct osmocom_ms *ms, struct msgb *msg);

static struct osmocom_ms *gprs_ms;
static lapdm_cb_t rr_rcv[2]; /* the mobile RR's L3 callback, by LAPDm entity */
enum rach_owner { RACH_RR, RACH_GRR };
static enum rach_owner rach_owner[8]; /* the channel requests in flight, oldest first */
static unsigned rach_n;

/* ---- the SIM's signals: upstream's modem_l23_subscr_signal_cb ---- */

/* GMM waits for the card's answer to an authentication it asked for; a circuit-switched
 * authentication's answer is not GMM's. */
static bool gmm_authenticating(void) {
	const struct gprs_gmm_entity *g;

	if (!g_gmm_ctx)
		return false;
	g = llist_first_entry_or_null(&g_gmm_ctx->gmme_list, struct gprs_gmm_entity, list);
	return g && (g->ms_fsm.fi->state == GPRS_GMM_MS_ST_REGISTERED_INITIATED ||
	             g->ms_fsm.fi->state == GPRS_GMM_MS_ST_RAU_INITIATED);
}

static int subscr_signal(unsigned int subsys, unsigned int signal, void *handler_data,
                         void *signal_data) {
	struct osmobb_l23_subscr_sim_auth_resp_sig_data *auth = signal_data;
	struct osmocom_ms *ms = signal_data;

	(void)handler_data;
	OSMO_ASSERT(subsys == SS_L23_SUBSCR);
	if (ms != gprs_ms)
		return 0;
	switch (signal) {
	case S_L23_SUBSCR_SIM_ATTACHED:
		return modem_gprs_attach_if_needed(ms);
	case S_L23_SUBSCR_SIM_DETACHED:
		return modem_gmm_gmmreg_detach_req(ms);
	case S_L23_SUBSCR_SIM_AUTH_RESP:
		if (!gmm_authenticating())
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

static bool rr_access(const struct osmocom_ms *ms) {
	return ms->rrlayer.state == GSM48_RR_ST_CONN_PEND;
}

static bool grr_access(const struct osmocom_ms *ms) {
	return ms->grr_fi->state == GRR_ST_PACKET_ACCESS;
}

static bool grr_transfer(const struct osmocom_ms *ms) {
	return ms->grr_fi->state == GRR_ST_PACKET_TRANSFER;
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
		if (rllh->c.msg_type == RSL_MT_CHAN_CONF && rach_n > 0) {
			/* A RACH confirmation: the oldest request in flight's. */
			enum rach_owner owner = rach_owner[0];

			memmove(rach_owner, rach_owner + 1, --rach_n * sizeof(rach_owner[0]));
			if (owner == RACH_GRR) {
				to_grr(ms, msg, le);
				if (!rr_access(ms)) {
					/* the RR counts its retransmissions from confirmations: not
					 * the packet access's */
					msgb_free(msg);
					return 0;
				}
			}
		}
	} else if ((rllh->c.msg_discr & 0xfe) == ABIS_RSL_MDISC_RLL &&
	           rllh->c.msg_type == RSL_MT_UNIT_DATA_IND && camped(ms) && !grr_transfer(ms) &&
	           (rllh->chan_nr == RSL_CHAN_BCCH || rllh->chan_nr == RSL_CHAN_PCH_AGCH)) {
		cell_block = true;
	}
	if (cell_block)
		to_grr(ms, msg, le);
	return rr_rcv[entity](msg, le, ctx);
}

/* ---- the layer-1 side: whose channel request, and the packet channel's release ---- */

/* Called by the L1CTL transport for every message layer23 sends (l1ctl_inproc.c). */
void osmo_l23_l1ctl_tx_hook(struct osmocom_ms *ms, const struct msgb *msg) {
	const struct l1ctl_hdr *h = (const struct l1ctl_hdr *)msg->data;
	bool packet;

	if (!ms->grr_fi || h->msg_type != L1CTL_RACH_REQ || rach_n >= sizeof(rach_owner) / sizeof(rach_owner[0]))
		return;
	/* The request of a side in its access state; the RR's when both are (it counts its
	 * retransmissions from the confirmations, the packet FSM's would follow). */
	packet = grr_access(ms) && !rr_access(ms);
	rach_owner[rach_n++] = packet ? RACH_GRR : RACH_RR;
}

/* Layer 1 dropped the request in flight (osmo_l1ctl_inproc_rach_dropped(): a packet access that
 * the packet channel ended); the confirmations before it came first, so it is the oldest. */
void osmo_l23_rach_dropped(struct osmocom_ms *ms) {
	(void)ms;
	if (rach_n > 0)
		memmove(rach_owner, rach_owner + 1, --rach_n * sizeof(rach_owner[0]));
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
	}
	/* In front of the mobile RR: the LAPDm channel was made anew before this open. */
	rr_rcv[0] = ms->lapdm_channel.lapdm_dcch.l3_cb;
	rr_rcv[1] = ms->lapdm_channel.lapdm_acch.l3_cb;
	lapdm_channel_set_l3(&ms->lapdm_channel, &rsl_tap, ms);
}
