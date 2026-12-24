/* SPDX-License-Identifier: MIT */
/* The packet access's radio resource (patches/modem-gprs-in-mobile.patch): the orders the packet
 * channel gets before it transmits, and the channels of a mobile allocation. */
#include <assert.h>
#include <string.h>

#include <osmocom/core/application.h>

#include "grr.c"

static char order[8]; /* what layer 1 was asked for, in order */
static uint8_t ta, power;
static uint16_t hop[64];
static uint8_t hops;
static unsigned forwarded;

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
	return 0;
}

int l1ctl_tx_dm_est_req_h0(struct osmocom_ms *ms, uint16_t arfcn, uint8_t chan_nr, uint8_t tsc,
                           uint8_t tch_mode, uint8_t audio_mode, uint8_t flags) {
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

int osmo_gprs_rlcmac_prim_lower_up(struct osmo_gprs_rlcmac_prim *prim) {
	forwarded++;
	return 0;
}

static struct osmo_gprs_rlcmac_prim any;
struct osmo_gprs_rlcmac_prim *osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(uint32_t fn, uint8_t *mac) { return &any; }
struct osmo_gprs_rlcmac_prim *osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_ready_ind(void) { return &any; }
struct osmo_gprs_rlcmac_prim *osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_cnf(uint8_t ts, uint32_t fn, uint8_t *data, uint8_t len) { return &any; }
struct osmo_gprs_rlcmac_prim *osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(uint8_t ts, uint32_t fn, uint8_t lev, uint16_t ber, int16_t ci, uint8_t *data, uint8_t len) { return &any; }
struct osmo_gprs_rlcmac_prim *osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(uint8_t ts, uint32_t fn, uint8_t usf) { return &any; }
int l1ctl_tx_ccch_mode_req(struct osmocom_ms *ms, uint8_t mode) { return 0; }
int l1ctl_tx_gprs_dl_tbf_cfg_req(struct osmocom_ms *ms, uint8_t ref, uint8_t mask, uint32_t fn, uint8_t tfi) { return 0; }
int l1ctl_tx_gprs_ul_block_req(struct osmocom_ms *ms, uint32_t fn, uint8_t tn, const uint8_t *data, size_t len) { return 0; }
int osmo_l1ctl_inproc_ul_tbf(struct osmocom_ms *ms, uint8_t ref, uint8_t mask, uint32_t fn, const uint8_t usf[8]) { return 0; }
int modem_gprs_attach_if_needed(struct osmocom_ms *ms) { return 0; }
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
	assert(!strcmp(order, "ph") && hops == 3 && hop[0] == 10 && hop[1] == 19 && hop[2] == 0);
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

int main(void) {
	static const struct log_info_cat cats[64] = {[DRR] = {.name = "DRR", .loglevel = LOGL_FATAL}};
	static const struct log_info logs = {.cat = cats, .num_cat = 64};

	osmo_init_logging2(NULL, &logs);
	check_orders();
	check_allocations();
	check_assignments();
	return 0;
}
