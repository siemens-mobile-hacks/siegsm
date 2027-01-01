/* SPDX-License-Identifier: MIT */
/* Drive the patched cell selection and RR paging paths on either side
 * of neighbour search. Inspect the stack's write queue in place of L1. */
#undef NDEBUG
#include <assert.h>
#include <string.h>

#include <arpa/inet.h>

#include <l1ctl_proto.h>
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/sysinfo.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/modem/grr.h>
#include <osmocom/core/fsm.h>
#include <osmocom/gsm/gsm48.h>
#include "gsm48_rr.c"
#include "l23_paging.h"

/* The app's globals (its main.c), the list the cell selection's cell is on. */
LLIST_HEAD(ms_list);
struct l23_global_config l23_cfg;
void *l23_ctx;
const struct l23_app_info l23_app_info;
char *config_dir = "";
void mobile_exit(struct osmocom_ms *ms, int force) { assert(0); }
struct msgb *gsm48_mmevent_msgb_alloc(int msg_type) { assert(0); }
int gsm48_mmevent_msg(struct osmocom_ms *ms, struct msgb *msg) { assert(0); }
int gsm_l1_tch_quality(void) { return 0x32; }
void osmo_l23_gprs_circuit_access(struct osmocom_ms *m) {}
bool osmo_l23_gprs_suspend(struct osmocom_ms *m, uint8_t request[11]) { return false; }
void osmo_l23_gprs_circuit_over(struct osmocom_ms *m, bool resumed) {}
static int tch_rxlev = -1;
int gsm_l1_tch_rxlev(void) { return tch_rxlev; }

#define SERV 517 /* DCS 1800: no band flag */
#define NEIGH 512

struct gsm322_neighbour *test_neighbour(struct gsm322_cellsel *cs, uint16_t arfcn);
void test_reselection(struct osmocom_ms *ms, struct gsm322_neighbour *nb);
void test_clock_set(struct osmocom_ms *ms, struct gsm322_neighbour *nb, bool read, int set);
time_t test_cell_time(void);
void test_measure_again(struct osmocom_ms *ms);
void test_lone_cell(struct osmocom_ms *ms);

static struct osmocom_ms *ms;
static struct gsm322_cellsel *cs;
static struct gsm322_neighbour *nb;
static struct gsm48_sysinfo *serving;

/* Camped on the serving cell, the layer 1 searching the neighbour cell (gsm322_nb_trigger_event()
 * has set cs->arfcn, cs->si and cs->neighbour to the neighbour's). */
static void camped(void) {
	ms = talloc_zero(NULL, struct osmocom_ms);
	ms->name = "test";
	cs = &ms->cellsel;
	cs->ms = ms;
	INIT_LLIST_HEAD(&cs->nb_list);
	INIT_LLIST_HEAD(&ms->l2_wq.msg_queue);
	ms->l2_wq.max_length = 16;
	cs->state = GSM322_C3_CAMPED_NORMALLY;
	cs->selected = 1;
	cs->sel_arfcn = SERV;
	serving = talloc_zero(ms, struct gsm48_sysinfo);
	serving->si3 = 1;
	serving->ccch_conf = 1; /* combined CCCH */
	cs->list[arfcn2index(SERV)].sysinfo = serving;
	memcpy(&cs->sel_si, serving, sizeof(cs->sel_si));
	nb = test_neighbour(cs, NEIGH);
	nb->state = GSM322_NB_RLA_C;
	cs->list[arfcn2index(NEIGH)].sysinfo = talloc_zero(ms, struct gsm48_sysinfo);
}

static void searching_neighbour(void) {
	cs->arfcn = NEIGH;
	cs->arfci = arfcn2index(NEIGH);
	cs->si = cs->list[cs->arfci].sysinfo;
	cs->neighbour = nb;
	cs->sync_pending = 1;
	cs->ccch_state = GSM322_CCCH_ST_INIT;
}

static void searching_serving(void) {
	cs->arfcn = SERV;
	cs->arfci = arfcn2index(SERV);
	cs->si = serving;
	cs->sync_pending = 1;
	cs->ccch_state = GSM322_CCCH_ST_INIT;
}

static void leave_idle(void) {
	int connected = cs->state == GSM322_C7_CAMPED_ANY_CELL ?
	        GSM322_CONNECTED_MODE_2 : GSM322_CONNECTED_MODE_1;
	struct msgb *msg = gsm322_msgb_alloc(GSM322_EVENT_LEAVE_IDLE);

	((struct gsm322_msg *)msg->data)->same_cell = 1;
	assert(gsm322_c_event(ms, msg) == 0);
	msgb_free(msg);
	assert(cs->state == connected);
	assert(cs->arfcn == SERV && cs->arfci == arfcn2index(SERV));
	assert(cs->si == serving);
	assert(cs->sync_pending == 1); /* nothing was asked of the layer 1 */
}

static void result(int signal, uint16_t arfcn) {
	struct osmobb_fbsb_res res = {.ms = ms, .band_arfcn = arfcn, .bsic = 0};

	assert(gsm322_l1_signal(SS_L1CTL, signal, NULL, &res) == 0);
}

/* What the layer 1 was asked: a reset, and a search for a cell or nothing. */
static void asked(uint16_t search) {
	struct msgb *msg;

	assert(!llist_empty(&ms->l2_wq.msg_queue));
	msg = msgb_dequeue(&ms->l2_wq.msg_queue);
	assert(msg->l1h == msg->data + 2 && ((struct l1ctl_hdr *)msg->l1h)->msg_type == L1CTL_RESET_REQ);
	msgb_free(msg);
	if (!search) {
		assert(llist_empty(&ms->l2_wq.msg_queue));
		return;
	}
	assert(!llist_empty(&ms->l2_wq.msg_queue));
	msg = msgb_dequeue(&ms->l2_wq.msg_queue);
	assert(((struct l1ctl_hdr *)msg->l1h)->msg_type == L1CTL_FBSB_REQ);
	assert(ntohs(((struct l1ctl_fbsb_req *)((struct l1ctl_hdr *)msg->l1h)->data)->band_arfcn) ==
	       search);
	msgb_free(msg);
	assert(llist_empty(&ms->l2_wq.msg_queue));
}

/* The serving cell is the one selected, as RR requires of an immediate assignment
 * (gsm48_rr_rx_imm_ass()). */
static void on_serving_cell(void) {
	assert(cs->selected && cs->sel_arfcn == SERV && !cs->neighbour && cs->si == serving);
	assert(cs->state == GSM322_CONNECTED_MODE_1);
}

static void measure_neighbour(void) {
	struct osmobb_neigh_pm_ind ind = {.ms = ms, .band_arfcn = NEIGH, .rx_lev = 55};
	for (int i = 0; i < 4; i++)
		assert(gsm322_l1_signal(SS_L1CTL, S_L1CTL_NEIGH_PM_IND, NULL, &ind) == 0);
}

/* A page arrives one measurement before neighbour search. The same
 * four indications must trigger that search when the page is unrelated. */
static void incoming_page(bool ours, bool limited) {
	camped();
	if (limited)
		cs->state = GSM322_C7_CAMPED_ANY_CELL;
	ms->settings.min_rxlev_dbm = -100;
	ms->rrlayer.ms = ms;
	ms->subscr.tmsi = 0x12345678;
	cs->arfcn = SERV;
	cs->arfci = arfcn2index(SERV);
	cs->si = serving;
	cs->ccch_state = GSM322_CCCH_ST_DATA;
	struct osmobb_neigh_pm_ind ind = {.ms = ms, .band_arfcn = NEIGH, .rx_lev = 55};
	for (unsigned i = 0; i < 3; i++)
		assert(!gsm322_l1_signal(SS_L1CTL, S_L1CTL_NEIGH_PM_IND, NULL, &ind));
	assert(!cs->neighbour && !cs->sync_pending && nb->rxlev_count == 3);

	struct msgb *msg = msgb_alloc(32, "page");
	assert(msg);
	msg->l3h = msgb_put(msg, sizeof(struct gsm48_paging1));
	memset(msg->l3h, 0, sizeof(struct gsm48_paging1));
	uint8_t mi[] = {5, 0xf4, 0x12, 0x34, 0x56, ours ? 0x78 : 0x79};
	memcpy(msgb_put(msg, sizeof(mi)), mi, sizeof(mi));
	assert(!gsm48_rr_rx_pag_req_1(ms, msg));
	msgb_free(msg);
	assert(!gsm322_l1_signal(SS_L1CTL, S_L1CTL_NEIGH_PM_IND, NULL, &ind));
	if (ours) {
		assert(ms->rrlayer.state == GSM48_RR_ST_CONN_PEND);
		assert(ms->rrlayer.paging_mi_type == GSM_MI_TYPE_TMSI);
		int connected = limited ? GSM322_CONNECTED_MODE_2 : GSM322_CONNECTED_MODE_1;
		assert(cs->state == connected && cs->sync_pending && !cs->neighbour);
		asked(SERV);
		result(S_L1CTL_FBSB_RESP, SERV);
		assert(!cs->sync_pending && cs->ccch_state == GSM322_CCCH_ST_SYNC);
		assert(cs->state == connected && !cs->neighbour && cs->selected);
		assert(cs->arfcn == SERV && cs->si == serving && llist_empty(&ms->l2_wq.msg_queue));
	} else {
		assert(ms->rrlayer.state == GSM48_RR_ST_IDLE);
		assert(cs->neighbour == nb && cs->sync_pending);
		asked(NEIGH);
	}
	talloc_free(ms);
}

static bool allow_probe;
static uint32_t ticket;
int osmo_l1ctl_idle_probe(uint16_t serv, uint16_t target, uint32_t token) {
	if (!allow_probe)
		return -ENOTSUP;
	assert(serv == SERV && target == NEIGH && token && token != ticket);
	ticket = token;
	return 0;
}
void gsm322_idle_probe_result(struct osmocom_ms *ms, uint32_t token, int result);

static void idle_probe(int carrier) {
	camped();
	ms->settings.min_rxlev_dbm = -100;
	cs->arfcn = SERV;
	cs->arfci = arfcn2index(SERV);
	cs->si = serving;
	cs->ccch_state = GSM322_CCCH_ST_DATA;
	allow_probe = true;
	ticket = 0;
	measure_neighbour();
	uint32_t first = ticket;
	assert(first && !cs->neighbour && !cs->sync_pending && cs->arfcn == SERV);
	assert(cs->si == serving && cs->ccch_state == GSM322_CCCH_ST_DATA);
	measure_neighbour();
	assert(first == ticket && llist_empty(&ms->l2_wq.msg_queue));
	if (carrier == 2)
		cs->state = GSM322_CONNECTED_MODE_1;
	gsm322_idle_probe_result(ms, first, carrier);
	if (carrier == 1) {
		assert(cs->neighbour == nb && cs->sync_pending);
		asked(NEIGH);
	} else {
		if (!carrier) {
			assert(ticket != first);
			gsm322_idle_probe_result(ms, first, 1);
			assert(!cs->neighbour && !cs->sync_pending);
			gsm322_idle_probe_result(ms, ticket, 0);
			assert(nb->state == GSM322_NB_NO_SYNC && nb->when);
		} else {
			assert(nb->state == GSM322_NB_RLA_C);
		}
		assert(cs->arfcn == SERV && cs->si == serving && !cs->neighbour);
		assert(!cs->sync_pending && llist_empty(&ms->l2_wq.msg_queue));
	}
	allow_probe = false;
	talloc_free(ms);
}

static void packet_access(void) {
	struct osmo_fsm_inst grr = {.state = GRR_ST_PACKET_ACCESS};
	camped();
	ms->grr_fi = &grr;
	ms->settings.min_rxlev_dbm = -100;
	cs->arfcn = SERV;
	cs->arfci = arfcn2index(SERV);
	cs->si = serving;
	measure_neighbour();
	assert(nb->rla_c_dbm > -100 && cs->arfcn == SERV && !cs->neighbour);
	assert(llist_empty(&ms->l2_wq.msg_queue));
	grr.state = GRR_ST_PACKET_TRANSFER;
	measure_neighbour();
	assert(cs->arfcn == SERV && !cs->neighbour && llist_empty(&ms->l2_wq.msg_queue));
	grr.state = GRR_ST_PACKET_IDLE;
	measure_neighbour();
	assert(cs->neighbour == nb && cs->sync_pending);
	asked(NEIGH);
	talloc_free(ms);
}

/* S75 returned to an unreserved cell after paging and
 * immediately failed the neighbour search. The serving SI is already
 * selected again during FBSB, but the receiver is still searching. */
static void idle_neighbour_failed(bool combined) {
	camped();
	ms->subscr.sim_valid = true;
	strcpy(ms->subscr.imsi, "001010000001001");
	ms->mmlayer.state = GSM48_MM_ST_MM_IDLE;
	ms->mmlayer.substate = GSM48_MM_SST_NORMAL_SERVICE;
	serving->ccch_conf = combined;
	serving->pag_mf_periods = 9;
	cs->sel_si = *serving;
	searching_neighbour();
	assert(!l23_paging(ms, false).period);
	result(S_L1CTL_FBSB_ERR, NEIGH);
	assert(cs->selected && cs->arfcn == SERV && cs->si == serving && !cs->neighbour);
	assert(cs->sync_pending && cs->ccch_mode == (combined ? CCCH_MODE_COMBINED : CCCH_MODE_NON_COMBINED));
	asked(SERV);
	assert(!l23_paging(ms, false).period);
	result(S_L1CTL_FBSB_RESP, SERV);
	assert(!cs->sync_pending && !cs->neighbour && cs->ccch_state == GSM322_CCCH_ST_SYNC);
	struct osmo_l1ctl_paging p = l23_paging(ms, false);
	assert(p.period == 9 && p.arfcn == SERV && p.combined == combined);
	assert(p.protected_mf == (combined ? 2 : 0));
	msgb_queue_free(&ms->l2_wq.msg_queue);
	talloc_free(ms);
}

static void initial_report(uint8_t channel, bool hopping) {
	camped();
	searching_serving();
	ms->rrlayer.ms = ms;
	lapdm_channel_init(&ms->lapdm_channel, LAPDM_MODE_MS);
	lapdm_channel_set_l1(&ms->lapdm_channel, l1ctl_ph_prim_cb, ms);
	struct gsm48_rr_cd *cd = &ms->rrlayer.cd_now;
	*cd = (struct gsm48_rr_cd){.chan_nr = channel, .arfcn = SERV, .h = hopping,
	                           .ind_tx_power = 7, .ind_ta = 3};
	uint16_t ma[] = {SERV, NEIGH};
	assert(!gsm48_rr_activate_channel(ms, cd, ma, 2));

	const uint8_t order[] = {L1CTL_PARAM_REQ, L1CTL_DM_EST_REQ, L1CTL_DATA_REQ};
	for (unsigned i = 0; i < sizeof(order); i++) {
		struct msgb *msg = msgb_dequeue(&ms->l2_wq.msg_queue);
		assert(msg);
		struct l1ctl_hdr *hdr = (void *)msg->l1h;
		assert(hdr->msg_type == order[i]);
		struct l1ctl_info_ul *ul = (void *)hdr->data;
		if (hdr->msg_type == L1CTL_DATA_REQ) {
			assert(ul->chan_nr == channel && ul->link_id == 0x40);
			assert(msgb_l1len(msg) >= sizeof(*hdr) + sizeof(*ul) + 23);
			const uint8_t *block = ul->payload;
			assert(block[0] == 7 && block[1] == 3);
			assert(block[5] == GSM48_PDISC_RR && block[6] == GSM48_MT_RR_MEAS_REP);
			const struct gsm48_meas_res *mr = (const void *)(block + 7);
			assert(mr->meas_valid == 1); /* No samples yet. */
		}
		msgb_free(msg);
	}
	assert(llist_empty(&ms->l2_wq.msg_queue));
	gsm48_rr_tch_period(ms, channel ^ 1);
	assert(llist_empty(&ms->l2_wq.msg_queue));
	for (unsigned i = 0; i < 3; i++) {
		ms->meas.frames = 1;
		ms->meas.rxlev = 34 + i;
		tch_rxlev = i == 2 ? 40 | 35 << 8 : -1; /* layer 1's own full and subset levels */
		gsm48_rr_tch_period(ms, channel);
		if (!gsm_l1_traffic(channel)) {
			assert(llist_empty(&ms->l2_wq.msg_queue));
			break;
		}
		struct msgb *msg = msgb_dequeue(&ms->l2_wq.msg_queue);
		assert(msg && llist_empty(&ms->l2_wq.msg_queue));
		struct l1ctl_hdr *hdr = (void *)msg->l1h;
		struct l1ctl_info_ul *ul = (void *)hdr->data;
		assert(hdr->msg_type == L1CTL_DATA_REQ && ul->chan_nr == channel && ul->link_id == 0x40);
		const struct gsm48_meas_res *mr = (const void *)(ul->payload + 7);
		assert(!mr->meas_valid && mr->rxlev_full == (i == 2 ? 40 : 34 + i));
		assert(mr->rxlev_sub == (i == 2 ? 35 : 34 + i));
		assert(mr->rxqual_full == 2 && mr->rxqual_sub == 3);
		assert(!ms->meas.frames && osmo_timer_pending(&ms->rrlayer.t_meas));
		msgb_free(msg);
	}
	ms->rrlayer.dm_est = 0;
	gsm48_rr_tch_period(ms, channel);
	assert(llist_empty(&ms->l2_wq.msg_queue));
	stop_rr_t_meas(&ms->rrlayer);
	lapdm_channel_exit(&ms->lapdm_channel);
	talloc_free(ms);
}

int main(void) {
	struct log_info log = {0};

	osmo_init_logging2(NULL, &log);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	camped();
	test_reselection(ms, nb);
	talloc_free(ms);
	idle_probe(-1);
	idle_probe(0);
	idle_probe(1);
	idle_probe(2);
	idle_neighbour_failed(true);
	idle_neighbour_failed(false);
	incoming_page(false, false);
	incoming_page(true, false);
	incoming_page(false, true);
	incoming_page(true, true);
	initial_report(0x0a, false);
	initial_report(0x0a, true);
	initial_report(0x20, false);
	packet_access();
	camped();
	cs->arfcn = SERV;
	ms->rrlayer.dm_est = 1;
	struct gsm48_rr_meas *r = &ms->rrlayer.meas;
	r->nc_num = 2;
	r->nc_arfcn[0] = SERV;
	r->nc_arfcn[1] = NEIGH;
	r->nc_rxlev_dbm[0] = r->nc_rxlev_dbm[1] = -128;
	measure_neighbour();
	assert(r->nc_rxlev_dbm[1] == -128);
	nb->state = GSM322_NB_SYSINFO;
	nb->when = test_cell_time();
	cs->list[arfcn2index(NEIGH)].sysinfo->bsic = 23;
	measure_neighbour();
	assert(r->nc_rxlev_dbm[0] == -128);
	assert(r->nc_rxlev_dbm[1] == -55 && r->nc_bsic[1] == 23);
	r->nc_rxlev_dbm[1] = -128;
	nb->when -= 31;
	measure_neighbour();
	assert(r->nc_rxlev_dbm[1] == -128);
	/* Read in the call: idle mode need not have known the cell. */
	gsm322_neighbour_id(ms, NEIGH, 24);
	llist_del(&nb->entry);
	measure_neighbour();
	assert(r->nc_rxlev_dbm[1] == -55 && r->nc_bsic[1] == 24);
	/* After a handover the cell selected in idle mode is a neighbour like any other. */
	r->nc_rxlev_dbm[1] = -128;
	cs->arfcn = NEIGH;
	cs->sel_arfcn = SERV;
	measure_neighbour();
	assert(r->nc_rxlev_dbm[1] == -128);
	cs->sel_arfcn = NEIGH;
	cs->arfcn = SERV;
	measure_neighbour();
	assert(r->nc_rxlev_dbm[1] == -55);
	/* Gone after three searches in vain, back with the next result, forgotten with the call. */
	for (unsigned i = 0; i < 3; i++) {
		r->nc_rxlev_dbm[1] = -128;
		measure_neighbour();
		assert(r->nc_rxlev_dbm[1] == -55 && r->nc_bsic[1] == 24);
		gsm322_neighbour_id(ms, NEIGH, 0xff);
	}
	r->nc_rxlev_dbm[1] = -128;
	measure_neighbour();
	assert(r->nc_rxlev_dbm[1] == -128);
	gsm322_neighbour_id(ms, NEIGH, 25);
	measure_neighbour();
	assert(r->nc_rxlev_dbm[1] == -55 && r->nc_bsic[1] == 25);
	r->nc_rxlev_dbm[1] = -128;
	cs->sel_arfcn = SERV;
	leave_idle();
	measure_neighbour();
	assert(r->nc_rxlev_dbm[1] == -128);
	ms->rrlayer.dm_est = 0;
	gsm322_neighbour_id(ms, NEIGH, 26); /* a late result */
	ms->rrlayer.dm_est = 1;
	measure_neighbour();
	assert(r->nc_rxlev_dbm[1] == -128);
	talloc_free(ms);

	for (int ok = 0; ok <= 1; ok++) {
		camped();
		cs->state = GSM322_C7_CAMPED_ANY_CELL;
		searching_neighbour();
		leave_idle();
		assert(!cs->neighbour && nb->state == GSM322_NB_NO_SYNC && nb->when);
		result(ok ? S_L1CTL_FBSB_RESP : S_L1CTL_FBSB_ERR, NEIGH);
		assert(cs->sync_pending);
		asked(SERV);
		result(S_L1CTL_FBSB_RESP, SERV);
		assert(!cs->sync_pending && cs->ccch_state == GSM322_CCCH_ST_SYNC);
		assert(!cs->neighbour && cs->selected && cs->arfcn == SERV);
		talloc_free(ms);
	}

	/* The neighbour's search fails: the retry is the serving cell's search, not a second
	 * one on the neighbour, and no neighbour is left selected when it succeeds. */
	camped();
	searching_neighbour();
	leave_idle();
	assert(cs->neighbour == NULL && nb->state == GSM322_NB_NO_SYNC && nb->when);
	result(S_L1CTL_FBSB_ERR, NEIGH);
	assert(cs->neighbour == NULL && cs->selected && cs->sync_pending == 1);
	asked(SERV);
	result(S_L1CTL_FBSB_RESP, SERV);
	assert(cs->ccch_state == GSM322_CCCH_ST_SYNC && cs->sync_pending == 0);
	on_serving_cell();
	talloc_free(ms);

	/* The neighbour's search succeeds: the layer 1 returns to the serving cell. */
	camped();
	searching_neighbour();
	leave_idle();
	result(S_L1CTL_FBSB_RESP, NEIGH);
	assert(cs->sync_pending == 1);
	asked(SERV);
	result(S_L1CTL_FBSB_RESP, SERV);
	assert(cs->ccch_state == GSM322_CCCH_ST_SYNC && cs->sync_pending == 0);
	on_serving_cell();
	talloc_free(ms);

	/* A search of the serving cell itself pending: left alone. */
	camped();
	searching_serving();
	leave_idle();
	assert(cs->neighbour == NULL && nb->state == GSM322_NB_RLA_C);
	result(S_L1CTL_FBSB_RESP, SERV);
	assert(cs->ccch_state == GSM322_CCCH_ST_SYNC && cs->sync_pending == 0);
	assert(llist_empty(&ms->l2_wq.msg_queue));
	on_serving_cell();
	talloc_free(ms);

	for (unsigned i = 0; i < 6; i++) {
		camped();
		cs->arfcn = SERV;
		test_clock_set(ms, nb, i & 1, ((int)(i / 2) - 1) * 86400);
		talloc_free(ms);
	}

	camped();
	test_measure_again(ms);
	talloc_free(ms);

	camped();
	test_lone_cell(ms);
	talloc_free(ms);
	return 0;
}
