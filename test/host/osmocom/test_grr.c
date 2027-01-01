/* SPDX-License-Identifier: MIT */
/* The packet access's radio resource (patches/modem-gprs-in-mobile.patch): the orders the packet
 * channel gets before it transmits, the channels of a mobile allocation, and the channel requests:
 * how many, how far apart and how long after an access that failed. */
#include <assert.h>
#include <string.h>

#include <osmocom/core/application.h>
#include <osmocom/core/timer.h>

#include "grr.c"

static char order[64]; /* what layer 1 was asked for, in order */
static uint8_t ta, power;
static uint16_t hop[64], channel;
static uint8_t hops;
static unsigned forwarded, ready, requests;
static double now, requested; /* the time, and the last channel request's */

static void note(char c) {
	size_t n = strlen(order);
	assert(n + 1 < sizeof(order));
	order[n] = c;
}

int osmo_l1ctl_inproc_pdch_param(struct osmocom_ms *ms, uint8_t new_ta, uint8_t tx_power) {
	(void)ms;
	ta = new_ta;
	power = tx_power;
	note('p');
	return 0;
}

int l1ctl_tx_rach_req(struct osmocom_ms *ms, uint8_t chan_nr, uint8_t link_id, uint8_t ra,
                      uint16_t offset, uint8_t combined, uint8_t uic) {
	note('r');
	requests++;
	requested = now;
	return 0;
}

int l1ctl_tx_dm_est_req_h0(struct osmocom_ms *ms, uint16_t arfcn, uint8_t chan_nr, uint8_t tsc,
                           uint8_t tch_mode, uint8_t audio_mode, uint8_t flags) {
	channel = arfcn;
	note('e');
	return 0;
}

int l1ctl_tx_dm_est_req_h1(struct osmocom_ms *ms, uint8_t maio, uint8_t hsn, uint16_t *ma,
                           uint8_t ma_len, uint8_t chan_nr, uint8_t tsc, uint8_t tch_mode,
                           uint8_t audio_mode, uint8_t flags) {
	memcpy(hop, ma, ma_len * sizeof(*ma));
	hops = ma_len;
	note('h');
	return 0;
}

static bool refuse; /* an assignment RLC/MAC can't follow */
int osmo_gprs_rlcmac_prim_lower_up(struct osmo_gprs_rlcmac_prim *prim) {
	forwarded++;
	return refuse ? -ENOTSUP : 0;
}

static struct osmo_gprs_rlcmac_prim any;
struct osmo_gprs_rlcmac_prim *osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(uint32_t fn, uint8_t *mac) { return &any; }
struct osmo_gprs_rlcmac_prim *osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_ready_ind(void) { ready++; return &any; }
struct osmo_gprs_rlcmac_prim *osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_cnf(uint8_t ts, uint32_t fn, uint8_t *data, uint8_t len) { return &any; }
struct osmo_gprs_rlcmac_prim *osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(uint8_t ts, uint32_t fn, uint8_t lev, uint16_t ber, int16_t ci, uint8_t *data, uint8_t len) { return &any; }
struct osmo_gprs_rlcmac_prim *osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(uint8_t ts, uint32_t fn, uint8_t usf) { return &any; }
int l1ctl_tx_ccch_mode_req(struct osmocom_ms *ms, uint8_t mode) { return 0; }
int l1ctl_tx_gprs_dl_tbf_cfg_req(struct osmocom_ms *ms, uint8_t ref, uint8_t mask, uint32_t fn, uint8_t tfi) { return 0; }
int l1ctl_tx_gprs_ul_block_req(struct osmocom_ms *ms, uint32_t fn, uint8_t tn, const uint8_t *data, size_t len) { return 0; }
int osmo_l1ctl_inproc_ul_tbf(struct osmocom_ms *ms, uint8_t ref, uint8_t mask, uint32_t fn, const uint8_t usf[8]) { return 0; }
uint16_t gsm_arfcn_refer_pcs(uint16_t cell, const struct gsm48_sysinfo *si, uint16_t arfcn) {
	assert(si);
	return cell & ARFCN_PCS && arfcn >= 512 && arfcn <= 810 ? arfcn | ARFCN_PCS : arfcn;
}
int modem_gprs_attach_if_needed(struct osmocom_ms *ms) { return 0; }
static unsigned left; /* cells */
void gsm322_packet_access_failed(struct osmocom_ms *ms) {
	assert(ms->grr_fi->state == GRR_ST_PACKET_NOT_READY);
	left++;
}
int modem_sync_to_cell(struct osmocom_ms *ms) { return 0; }
int gsm48_decode_sysinfo1(struct gsm48_sysinfo *s, const struct gsm48_system_information_type_1 *si, int len) { return 0; }
int gsm48_decode_sysinfo3(struct gsm48_sysinfo *s, const struct gsm48_system_information_type_3 *si, int len) { return 0; }
int gsm48_decode_sysinfo4(struct gsm48_sysinfo *s, const struct gsm48_system_information_type_4 *si, int len) { return 0; }
int gsm48_decode_sysinfo13(struct gsm48_sysinfo *s, const struct gsm48_system_information_type_13 *si, int len) { return 0; }

static struct osmocom_ms ms;

static void cell_channels(unsigned count, bool zero) {
	memset(ms.cellsel.sel_si.freq, 0, sizeof(ms.cellsel.sel_si.freq));
	for (unsigned i = 0; i < count; i++)
		ms.cellsel.sel_si.freq[10 + i].mask = 1;
	ms.cellsel.sel_si.freq[0].mask = zero;
}

static void check_orders(void) {
	struct osmo_fsm_inst *fi = osmo_fsm_inst_alloc(&grr_fsm_def, NULL, &ms, LOGL_DEBUG, NULL);
	struct osmo_gprs_rlcmac_l1ctl_prim lp = {.rach_req.ra = 0x78};

	assert(fi);
	ms.cellsel.sel_si.ms_txpwr_max_cch = 7;
	fi->state = GRR_ST_PACKET_IDLE;
	assert(!osmo_fsm_inst_dispatch(fi, GRR_EV_CHAN_ACCESS_REQ, &lp));
	assert(!strcmp(order, "pr") && ta == INPROC_TA_NONE && power == 7);

	static const uint8_t advances[] = {12, INPROC_TA_NONE};
	for (unsigned i = 0; i < sizeof(advances); i++) {
		memset(order, 0, sizeof(order));
		lp = (struct osmo_gprs_rlcmac_l1ctl_prim){.pdch_est_req = {.ts_nr = 7, .ta = advances[i], .arfcn = 30}};
		osmo_fsm_inst_dispatch(fi, GRR_EV_PDCH_ESTABLISH_REQ, &lp);
		assert(!strcmp(order, "pe") && ta == advances[i] && power == 7);
		fi->state = GRR_ST_PACKET_IDLE;
	}

	/* Ten channels and ARFCN 0, which counts last: the lowest, the tenth and the eleventh. */
	cell_channels(10, true);
	memset(order, 0, sizeof(order));
	lp = (struct osmo_gprs_rlcmac_l1ctl_prim){.pdch_est_req = {.fh = true, .ta = 3,
	        .fhp = {.ma_len = 2, .ma = {0x06, 0x01}}}};
	osmo_fsm_inst_dispatch(fi, GRR_EV_PDCH_ESTABLISH_REQ, &lp);
	assert(!strcmp(order, "ph") && hops == 3 && hop[0] == 0 && hop[1] == 10 && hop[2] == 19);

	/* A packet channel of a PCS 1900 cell, whose number DCS 1800 has too. */
	for (unsigned pcs = 0; pcs < 2; pcs++) {
		fi->state = GRR_ST_PACKET_IDLE;
		ms.cellsel.sel_arfcn = pcs ? 600 | ARFCN_PCS : 600;
		lp = (struct osmo_gprs_rlcmac_l1ctl_prim){.pdch_est_req = {.ts_nr = 7, .arfcn = 610}};
		osmo_fsm_inst_dispatch(fi, GRR_EV_PDCH_ESTABLISH_REQ, &lp);
		assert(channel == (pcs ? 610 | ARFCN_PCS : 610));
		memset(ms.cellsel.sel_si.freq, 0, sizeof(ms.cellsel.sel_si.freq));
		ms.cellsel.sel_si.freq[620].mask = 1;
		fi->state = GRR_ST_PACKET_IDLE;
		lp = (struct osmo_gprs_rlcmac_l1ctl_prim){.pdch_est_req = {.fh = true,
		        .fhp = {.ma_len = 1, .ma = {0x01}}}};
		osmo_fsm_inst_dispatch(fi, GRR_EV_PDCH_ESTABLISH_REQ, &lp);
		assert(hops == 1 && hop[0] == (pcs ? 620 | ARFCN_PCS : 620));
	}
	ms.cellsel.sel_arfcn = 0;
	osmo_fsm_inst_free(fi);
}

static void check_allocations(void) {
	uint8_t all[8];
	uint16_t ma[64];

	memset(all, 0xff, sizeof(all));
	/* A cell with fewer channels than the octets have bits, and one with more. */
	cell_channels(3, false);
	assert(grr_hopping_channels(&ms, all, 8, ma) == 3 && ma[2] == 12);
	cell_channels(100, true);
	assert(grr_hopping_channels(&ms, all, 1, ma) == 8 && ma[7] == 17);
	assert(grr_hopping_channels(&ms, all, 8, ma) == 64 && ma[63] == 73);
	assert(grr_hopping_channels(&ms, all, 0, ma) == 0);
	/* ARFCN 0 has the cell allocation's last bit, and the hopping list's first place (TS 45.002 6.2.3). */
	cell_channels(3, false);
	ms.cellsel.sel_si.freq[0].mask = 1;
	assert(grr_hopping_channels(&ms, (const uint8_t[]){0x0a}, 1, ma) == 2 && ma[0] == 0 && ma[1] == 11);
	assert(grr_hopping_channels(&ms, (const uint8_t[]){0x08}, 1, ma) == 1 && ma[0] == 0);
	assert(grr_hopping_channels(&ms, (const uint8_t[]){0x07}, 1, ma) == 3 && ma[0] == 10);
}

static unsigned assignment(bool hopping, uint8_t len, uint8_t octet) {
	uint8_t raw[23 + 16] = {0x2d, 0x06, 0x3f, 0x30};
	struct gsm48_imm_ass *ia = (void *)raw;
	struct msgb *msg = msgb_alloc(64, "assignment");
	unsigned before = forwarded;

	ia->chan_desc.h0.h = hopping;
	ia->mob_alloc_len = len;
	memset(ia->mob_alloc, octet, 8);
	msg->l3h = msgb_put(msg, 23);
	memcpy(msg->l3h, raw, 23);
	grr_rx_imm_ass(&ms, msg);
	msgb_free(msg);
	return forwarded - before;
}

/* An assignment that leaves nothing to hop over never reaches RLC/MAC: the access goes on. */
static void check_assignments(void) {
	cell_channels(10, false);
	assert(assignment(false, 0, 0) == 1);
	assert(assignment(true, 2, 1) == 1);
	assert(assignment(true, 2, 0) == 0);
	assert(assignment(true, 0, 0xff) == 0);
	assert(assignment(true, 9, 0xff) == 0);
	assert(assignment(false, 200, 0) == 0);
	cell_channels(0, false);
	assert(assignment(true, 2, 0xff) == 0);
}

static void pass(double seconds) {
	const double end = now + seconds;

	while (now < end) {
		now += 0.001;
		osmo_gettimeofday_override_time = (struct timeval){1000 + (long)now, (long)((now - (long)now) * 1e6)};
		osmo_timers_prepare();
		osmo_timers_update();
	}
}

static unsigned block(uint32_t event, const uint8_t *l3, size_t len) {
	struct msgb *msg = msgb_alloc(64, "block");
	unsigned before = forwarded;

	msg->l3h = msgb_put(msg, 23);
	memset(msg->l3h, 0x2b, 23);
	memcpy(msg->l3h, l3, len);
	assert(!osmo_fsm_inst_dispatch(ms.grr_fi, event, msg));
	msgb_free(msg);
	return forwarded - before;
}

/* A system information 13 on the BCCH: RLC/MAC gets each one, and the cell is usable. */
static void bcch(void) {
	static const uint8_t si13[] = {0x01, 0x06, 0x00};
	unsigned before = ready;
	bool was_ready = ms.grr_fi->state != GRR_ST_PACKET_NOT_READY;

	assert(block(GRR_EV_BCCH_BLOCK_IND, si13, sizeof(si13)) == (was_ready ? 1 : 2));
	assert(ready - before == !was_ready && ms.grr_fi->state != GRR_ST_PACKET_NOT_READY);
}

static void request(void) {
	struct osmo_gprs_rlcmac_l1ctl_prim lp = {.rach_req.ra = 0x78};

	memset(order, 0, sizeof(order));
	requests = 0;
	assert(!osmo_fsm_inst_dispatch(ms.grr_fi, GRR_EV_CHAN_ACCESS_REQ, &lp));
}

/* The last request is answered with an assignment that RLC/MAC refuses. */
static void refused(void) {
	struct gsm48_req_ref ref = {.t1 = requests & 31, .t2 = 4};
	uint8_t raw[23] = {0x2d, 0x06, 0x3f, 0x10};
	struct gsm48_imm_ass *ia = (void *)raw;

	assert(!osmo_fsm_inst_dispatch(ms.grr_fi, GRR_EV_CHAN_ACCESS_CNF, &ref));
	ref.ra = grr_ra.cr_ra;
	ia->req_ref = ref;
	refuse = true;
	assert(block(GRR_EV_PCH_AGCH_BLOCK_IND, raw, sizeof(raw)) == 1);
	refuse = false;
	assert(ms.grr_fi->state == GRR_ST_PACKET_ACCESS);
}

/* TS 44.018 3.5.2.1.2: Max retrans + 1 requests, S to S + T - 1 slots apart, and T + 2S to the end.
 * An answer that can't be followed changes none of it. */
static void check_requests(uint8_t retrans, uint8_t t, bool combined, unsigned s, bool answered) {
	const double slot = combined ? 51 * 0.12 / 26 / 27 : 0.12 / 26;
	double last;

	ms.cellsel.sel_si.max_retrans = retrans;
	ms.cellsel.sel_si.tx_integer = t;
	ms.cellsel.sel_si.ccch_conf = combined;
	request();
	for (unsigned i = 1; i <= retrans; i++) {
		assert(requests == i);
		if (answered)
			refused();
		last = requested;
		while (requests == i && ms.grr_fi->state == GRR_ST_PACKET_ACCESS)
			pass(0.001);
		assert(requested - last > s * slot - 0.004 && requested - last < (s + t - 1) * slot + 0.004);
	}
	last = now;
	if (answered)
		refused();
	while (ms.grr_fi->state == GRR_ST_PACKET_ACCESS)
		pass(0.001);
	assert(requests == retrans + 1u && ms.grr_fi->state == GRR_ST_PACKET_NOT_READY);
	assert(now - last > (t + 2 * s) * slot - 0.004 && now - last < (t + 2 * s) * slot + 0.004);
}

static void check_access(void) {
	static const uint8_t page[] = {0x15, 0x06, 0x21, 0x00, 0x05, 0xf4, 1, 2, 3, 4};
	struct osmo_gprs_rlcmac_l1ctl_prim lp = {.pdch_est_req = {.ts_nr = 7, .arfcn = 30}};
	struct gsm48_req_ref ref = {.t1 = 3, .t2 = 4};
	struct gsm48_sysinfo *si = &ms.cellsel.sel_si;

	osmo_gettimeofday_override = true;
	osmo_gettimeofday_override_time = (struct timeval){.tv_sec = 1000};
	ms.grr_fi = osmo_fsm_inst_alloc(&grr_fsm_def, NULL, &ms, LOGL_DEBUG, NULL);
	assert(ms.grr_fi);
	si->si1 = si->si3 = si->si4 = si->si13 = si->gprs.supported = 1;
	ms.cellsel.sel_arfcn = 30;
	bcch();
	bcch();
	check_requests(4, 9, false, 76, false);

	/* No answer: 13 s without a request, in which a page and an assignment are heard. */
	bcch();
	request();
	pass(12.5);
	assert(!requests && ms.grr_fi->state == GRR_ST_PACKET_IDLE);
	assert(block(GRR_EV_PCH_AGCH_BLOCK_IND, page, sizeof(page)) == 1);
	pass(0.6);
	assert(requests == 1 && ms.grr_fi->state == GRR_ST_PACKET_ACCESS);
	assert(block(GRR_EV_PCH_AGCH_BLOCK_IND, page, sizeof(page)) == 1);

	/* Rejected: only our request's entry counts, and its wait indication is the pause. */
	uint8_t rej[19] = {0x4d, 0x06, 0x3a, 0x00};
	memset(rej + 3, 0xff, sizeof(rej) - 3);
	assert(!osmo_fsm_inst_dispatch(ms.grr_fi, GRR_EV_CHAN_ACCESS_CNF, &ref));
	block(GRR_EV_PCH_AGCH_BLOCK_IND, rej, sizeof(rej));
	assert(ms.grr_fi->state == GRR_ST_PACKET_ACCESS);
	ref.ra = grr_ra.cr_ra;
	memcpy(rej + 12, &ref, 3);
	rej[15] = 60;
	block(GRR_EV_PCH_AGCH_BLOCK_IND, rej, sizeof(rej));
	assert(ms.grr_fi->state == GRR_ST_PACKET_NOT_READY);
	bcch();
	request();
	pass(59.5);
	assert(!requests);
	pass(0.6);
	assert(requests == 1);

	/* Another cell has no pause. */
	while (ms.grr_fi->state == GRR_ST_PACKET_ACCESS)
		pass(0.001);
	bcch();
	ms.cellsel.sel_arfcn = 31;
	request();
	assert(requests == 1);
	while (ms.grr_fi->state == GRR_ST_PACKET_ACCESS)
		pass(0.001);

	/* A downlink assignment in the pause takes the request's place. */
	bcch();
	request();
	assert(!osmo_fsm_inst_dispatch(ms.grr_fi, GRR_EV_PDCH_ESTABLISH_REQ, &lp));
	assert(ms.grr_fi->state == GRR_ST_PACKET_TRANSFER);
	assert(!osmo_fsm_inst_dispatch(ms.grr_fi, GRR_EV_PDCH_RELEASE_REQ, NULL));
	bcch();
	pass(14);
	assert(!requests && ms.grr_fi->state == GRR_ST_PACKET_IDLE);

	/* A circuit connection: an access under way ends, none starts, and no pause follows. */
	request();
	assert(requests == 1);
	ms.rrlayer.state = GSM48_RR_ST_DEDICATED;
	pass(10);
	assert(requests == 1 && ms.grr_fi->state == GRR_ST_PACKET_NOT_READY);
	bcch();
	request();
	assert(!requests && ms.grr_fi->state == GRR_ST_PACKET_NOT_READY);
	ms.rrlayer.state = GSM48_RR_ST_IDLE;
	bcch();
	check_requests(1, 50, false, 55, false);
	ms.cellsel.sel_arfcn = 32;
	bcch();
	check_requests(7, 32, true, 115, false);
	osmo_timer_del(&grr_ra.pause);
	osmo_fsm_inst_free(ms.grr_fi);
}

/* A cell that always answers so: each access has its 13 s, and the second one leaves it. */
static void check_refused(void) {
	ms.grr_fi = osmo_fsm_inst_alloc(&grr_fsm_def, NULL, &ms, LOGL_DEBUG, NULL);
	ms.cellsel.sel_arfcn = 33;
	grr_ra.failures = left = 0;
	bcch();
	check_requests(4, 9, false, 76, true);
	assert(!left);
	bcch();
	request(); /* RLC/MAC's at once, for the data that waits */
	pass(12.9);
	assert(!requests);
	pass(0.2);
	assert(requests == 1);
	while (ms.grr_fi->state == GRR_ST_PACKET_ACCESS) {
		refused();
		for (unsigned i = requests; requests == i && ms.grr_fi->state == GRR_ST_PACKET_ACCESS;)
			pass(0.001);
	}
	assert(requests == 5 && left == 1);
	osmo_timer_del(&grr_ra.pause);
	osmo_fsm_inst_free(ms.grr_fi);
}

static void unanswered(void) {
	bcch();
	request();
	pass(14);
	while (ms.grr_fi->state == GRR_ST_PACKET_ACCESS)
		pass(0.001);
	assert(requests);
}

/* The second access in a row without an answer is a reason to leave the cell. */
static void check_deaf_cell(void) {
	struct osmo_gprs_rlcmac_l1ctl_prim lp = {.pdch_est_req = {.ts_nr = 7, .arfcn = 30}};

	ms.grr_fi = osmo_fsm_inst_alloc(&grr_fsm_def, NULL, &ms, LOGL_DEBUG, NULL);
	ms.cellsel.sel_si.max_retrans = 1;
	grr_ra.failures = left = 0;
	unanswered();
	assert(!left);
	unanswered();
	assert(left == 1);
	unanswered();
	assert(left == 1);
	/* a channel in between */
	bcch();
	assert(!osmo_fsm_inst_dispatch(ms.grr_fi, GRR_EV_PDCH_ESTABLISH_REQ, &lp));
	assert(!osmo_fsm_inst_dispatch(ms.grr_fi, GRR_EV_PDCH_RELEASE_REQ, NULL));
	unanswered();
	assert(left == 1);
	unanswered();
	assert(left == 2);
	osmo_timer_del(&grr_ra.pause);
	osmo_fsm_inst_free(ms.grr_fi);
}

int main(void) {
	static const struct log_info_cat cats[64] = {[DRR] = {.name = "DRR", .loglevel = LOGL_FATAL}};
	static const struct log_info logs = {.cat = cats, .num_cat = 64};

	osmo_init_logging2(NULL, &logs);
	check_orders();
	check_allocations();
	check_assignments();
	check_access();
	check_refused();
	check_deaf_cell();
	return 0;
}
