/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include "../../../src/l1.c"

static int refusal;
static unsigned confirmations, requests, verified;
static struct gsm_l1_msg last, before_last;
static uint32_t frame;
static unsigned replayed, status_reads;
static uint8_t verify_sw[2] = {0x91, 10};
static int card_tries = 3, card_puk_tries = 10, verify_len = 2;
static enum siegsm_pin_result told;
static uint8_t told_tries;
static struct gsm_l1_channel camped = {.band = GSM_L1_BAND_DCS1800, .arfcn = 600};

static struct osmo_l1ctl_neighbour_id identified;

void cbch_resync(void) {}
void cbch_si3(const uint8_t block[23]) { (void)block; }
bool cbch_si4(const uint8_t block[23], uint16_t arfcn, uint8_t *tsc) {
	(void)block;
	(void)arfcn;
	(void)tsc;
	return false;
}
int cbch_block(uint32_t fn, bool good, const uint8_t block[23]) {
	(void)fn;
	(void)good;
	(void)block;
	return -1;
}
int gsm_l1_request(const struct gsm_l1_msg *req) {
	requests++;
	before_last = last;
	last = *req;
	return refusal;
}

static unsigned block_ber10k;
int osmo_l1ctl_inproc_rx(const uint8_t *msg, size_t len) {
	assert(len >= sizeof(struct l1ctl_hdr));
	if (msg[0] == L1CTL_DATA_IND) {
		replayed++;
		return 0;
	}
	if (msg[0] == L1CTL_FBSB_CONF && msg[1] == INPROC_NEIGHBOUR_ID) {
		assert(len == sizeof(struct l1ctl_hdr) + sizeof(identified));
		memcpy(&identified, msg + sizeof(struct l1ctl_hdr), sizeof(identified));
	}
	if (msg[0] == L1CTL_RESET_CONF || msg[0] == L1CTL_FBSB_CONF)
		return 0;
	if (msg[0] == L1CTL_GPRS_DL_BLOCK_IND) {
		const struct l1ctl_gprs_dl_block_ind *ind = (const void *)(msg + sizeof(struct l1ctl_hdr));

		block_ber10k = ntohs(ind->meas.ber10k);
		return 0;
	}
	assert(msg[0] == L1CTL_CCCH_MODE_CONF || msg[0] == L1CTL_SIM_CONF);
	if (msg[0] == L1CTL_SIM_CONF)
		assert(len >= sizeof(struct l1ctl_hdr) + 2); /* layer23 waits for ever without a status */
	confirmations++;
	return 0;
}

int gsm_l1_sim(const uint8_t *apdu, size_t len, uint8_t *resp, size_t max) {
	assert(apdu && max >= 2);
	if (apdu[1] == 0x20 || apdu[1] == 0x2c) {
		assert(len == (apdu[1] == 0x20 ? 13 : 21));
		memcpy(resp, verify_sw, 2);
		return verify_len;
	}
	if (apdu[1] == 0xa4) {
		memcpy(resp, (uint8_t[]){0x9f, 22}, 2);
		return 2;
	}
	/* STATUS and GET RESPONSE: the MF, with CHV1's counter in the 19th octet. */
	assert(len == 5 && apdu[4] == 22 && max >= 24);
	status_reads += apdu[1] == 0xf2;
	if (card_tries < 0) {
		memcpy(resp, (uint8_t[]){0x6d, 0}, 2);
		return 2;
	}
	memset(resp, 0, 24);
	resp[4] = 0x3f;
	resp[6] = 1;
	resp[18] = 0x80 | card_tries;
	resp[19] = 0x80 | card_puk_tries;
	resp[22] = 0x90;
	return 24;
}

static bool pin_lost;
static unsigned pin_lost_told;
bool sim_take_pin_lost(void) {
	bool lost = pin_lost;
	pin_lost = false;
	return lost;
}
void osmo_l23_sim_pin_lost(void) { pin_lost_told++; }

void siegsm_event_pin_result(enum siegsm_pin_result result, uint8_t tries) {
	told = result;
	told_tries = tries;
	verified++;
}

static unsigned unblocked;
static enum siegsm_pin_result puk_told;
static uint8_t puk_told_tries;

void toolkit_look(void) {}
void siegsm_event_code_result(enum l23_sim_code code, enum siegsm_pin_result result, uint8_t tries) {
	(void)code;
	(void)result;
	(void)tries;
}

void siegsm_event_puk_result(enum siegsm_pin_result result, uint8_t tries) {
	puk_told = result;
	puk_told_tries = tries;
	unblocked++;
}

void gsm_l1_tch_trace(struct gsm_l1_tch_trace *out) {
	(void)out;
	abort();
}

static int submit(uint8_t type, const void *data, size_t n) {
	uint8_t buf[MSG_MAX] = {type};
	assert(n + sizeof(struct l1ctl_hdr) <= sizeof(buf));
	memcpy(buf + sizeof(struct l1ctl_hdr), data, n);
	return request(buf, n + sizeof(struct l1ctl_hdr));
}

static void verify(uint8_t sw1, uint8_t sw2, enum siegsm_pin_result want, uint8_t tries) {
	uint8_t pin[13] = {0xa0, 0x20, 0, 1, 8};
	verify_sw[0] = sw1;
	verify_sw[1] = sw2;
	(void)submit(L1CTL_SIM_REQ, pin, sizeof(pin));
	assert(told == want && told_tries == tries);
}

/* The count is the card's own, not three at every start. */
static void pin_counter(void) {
	pin_tries = -1;
	card_tries = 1;
	assert(l1_pin_tries() == -1);
	assert(!submit(L1CTL_SIM_REQ, (uint8_t[]){0xa0, 0xa4, 0, 0, 2, 0x3f, 0}, 7));
	assert(!submit(L1CTL_SIM_REQ, (uint8_t[]){0xa0, 0xc0, 0, 0, 22}, 5));
	assert(l1_pin_tries() == 1);
	card_tries = 2;
	verify(0x98, 4, SIEGSM_PIN_WRONG, 2);
	assert(status_reads == 1 && l1_pin_tries() == 2);
	card_tries = -1; /* no STATUS: the count is unknown, not guessed */
	verify(0x98, 4, SIEGSM_PIN_WRONG, 0);
	assert(l1_pin_tries() == -1);
	card_tries = 0;
	verify(0x98, 4, SIEGSM_PIN_BLOCKED, 0);
	verify(0x98, 0x40, SIEGSM_PIN_BLOCKED, 0);
	assert(l1_pin_tries() == 0);
	card_tries = 3;
	verify(0x90, 0, SIEGSM_PIN_OK, 0);
	assert(l1_pin_tries() == 3);
	/* No verdict: the card may have counted the PIN all the same, so its tries are read again. */
	unsigned reads = status_reads;
	verify(0x6f, 0, SIEGSM_PIN_ERROR, 3);
	assert(status_reads == reads + 1 && l1_pin_tries() == 3);
	verify_len = -EIO;
	card_tries = 2;
	verify(0x6f, 0, SIEGSM_PIN_ERROR, 2);
	assert(status_reads == reads + 2 && l1_pin_tries() == 2);
	card_tries = 0;
	verify(0x6f, 0, SIEGSM_PIN_BLOCKED, 0);
	card_tries = -1; /* a silent card */
	verify(0x6f, 0, SIEGSM_PIN_ERROR, 0);
	assert(l1_pin_tries() == -1);
}

/* A card that lost its PIN in a reset: told once, not before a response is fetched. */
static void pin_gone(void) {
	card_tries = 2;
	pin_lost = true;
	assert(!submit(L1CTL_SIM_REQ, (uint8_t[]){0xa0, 0xa4, 0, 0, 2, 0x3f, 0}, 7));
	assert(!pin_lost_told);
	assert(!submit(L1CTL_SIM_REQ, (uint8_t[]){0xa0, 0xc0, 0, 0, 22}, 5));
	assert(pin_lost_told == 1 && l1_pin_tries() == 2);
	assert(!submit(L1CTL_SIM_REQ, (uint8_t[]){0xa0, 0xf2, 0, 0, 22}, 5));
	assert(pin_lost_told == 1);
}

static void unblock(uint8_t sw1, uint8_t sw2, enum siegsm_pin_result want, uint8_t tries) {
	uint8_t cmd[21] = {0xa0, 0x2c, 0, 0, 16};
	unsigned before = unblocked, pins = verified;
	verify_sw[0] = sw1;
	verify_sw[1] = sw2;
	(void)submit(L1CTL_SIM_REQ, cmd, sizeof(cmd));
	assert(unblocked == before + 1 && verified == pins);
	assert(puk_told == want && puk_told_tries == tries);
}

static void puk_counter(void) {
	verify_len = 2;
	puk_tries = -1;
	card_tries = 0;
	card_puk_tries = 7;
	verify(0x98, 0x40, SIEGSM_PIN_BLOCKED, 0);
	assert(!l1_pin_tries() && l1_puk_tries() == 7);
	card_puk_tries = 6;
	unblock(0x98, 4, SIEGSM_PIN_WRONG, 6);
	assert(!l1_pin_tries() && l1_puk_tries() == 6);
	unblock(0x6f, 0, SIEGSM_PIN_ERROR, 6);
	assert(l1_puk_tries() == 6);
	card_puk_tries = 5;
	verify_len = -EIO;
	unblock(0x6f, 0, SIEGSM_PIN_ERROR, 5);
	verify_len = 2;
	assert(l1_puk_tries() == 5);
	card_tries = -1; /* no STATUS */
	unblock(0x98, 4, SIEGSM_PIN_WRONG, 0);
	assert(l1_puk_tries() == -1);
	unblock(0x98, 0x40, SIEGSM_PIN_BLOCKED, 0);
	assert(!l1_puk_tries());
	card_tries = card_puk_tries = 0;
	unblock(0x98, 4, SIEGSM_PIN_BLOCKED, 0);
	assert(!l1_puk_tries());
	unblock(0x90, 0, SIEGSM_PIN_OK, 0);
	assert(l1_pin_tries() == 3 && l1_puk_tries() == 10);
	/* CHV2's unblock is nobody's PUK here. */
	uint8_t chv2[21] = {0xa0, 0x2c, 0, 2, 16};
	unsigned before = unblocked;
	(void)submit(L1CTL_SIM_REQ, chv2, sizeof(chv2));
	assert(unblocked == before);
}

/* A held reset is answered with the camped cell's own system information only. */
static void resync(unsigned want) {
	struct l1ctl_reset reset = {.type = L1CTL_RES_T_FULL};
	struct l1ctl_fbsb_req search = {.band_arfcn = htons(band_arfcn_of(camped.band, camped.arfcn))};
	replayed = 0;
	assert(!submit(L1CTL_RESET_REQ, &reset, sizeof(reset)));
	assert(!submit(L1CTL_FBSB_REQ, &search, sizeof(search)));
	assert(replayed == want);
}

static void system_information(void) {
	struct gsm_l1_msg si = {.type = GSM_L1_DATA_IND, .data_ind = {.chan_nr = 0x80, .cell = camped}};
	si_keep(0, &si);
	si_keep(3, &si);
	resync(2);
	si.data_ind.cell.arfcn++;
	si_keep(1, &si);
	resync(2);
	si_keep(0, &si);
	resync(1);
	si_forget();
	resync(0);
}

/* The packet channel's timing advance and power stay apart from the dedicated channel's. */
static void channel_orders(void) {
	uint8_t msg[sizeof(struct l1ctl_info_ul) + sizeof(struct l1ctl_par_req)] = {CHAN_PDCH};
	struct l1ctl_par_req *req = (void *)(msg + sizeof(struct l1ctl_info_ul));

	req->ta = (int8_t)INPROC_TA_NONE;
	req->tx_power = 7;
	assert(!submit(L1CTL_PARAM_REQ, msg, sizeof(msg)));
	assert(last.type == GSM_L1_PDCH_PARAM_REQ);
	assert(last.pdch_param.timing_advance == GSM_L1_PDCH_TA_NONE && last.pdch_param.tx_power == 7);
	req->ta = 63;
	req->tx_power = INPROC_POWER_KEEP;
	assert(!submit(L1CTL_PARAM_REQ, msg, sizeof(msg)));
	assert(last.type == GSM_L1_PDCH_PARAM_REQ);
	assert(last.pdch_param.timing_advance == 63 && last.pdch_param.tx_power == GSM_L1_PDCH_POWER_KEEP);
	msg[0] = 0x41; /* SDCCH/8 */
	req->ta = 4;
	req->tx_power = 9;
	assert(!submit(L1CTL_PARAM_REQ, msg, sizeof(msg)));
	assert(last.type == GSM_L1_PARAM_REQ && last.param.timing_advance == 4 && last.param.tx_power == 9);
}

/* The uplink's power parameters come after the same request, with nothing else changed. */
static void power_parameters(void) {
	struct {
		struct l1ctl_info_ul ul;
		struct l1ctl_par_req req;
		struct osmo_l1ctl_packet_power power;
	} __attribute__((packed)) msg = {
	        .ul.chan_nr = CHAN_PDCH, .req = {.ta = INPROC_TA_KEEP, .tx_power = INPROC_POWER_KEEP},
	        .power = {.alpha = 5, .gamma = {1, 2, 3, 4, 5, 6, 7, 8}, .cell_alpha = 6, .t_avg_w = 13,
	                  .t_avg_t = 9, .pb = 3, .pc_meas_chan = 1, .n_avg_i = 4}};
	const struct gsm_l1_pdch_power *p = &last.pdch_param.power;

	assert(!submit(L1CTL_PARAM_REQ, &msg, sizeof(msg)));
	assert(last.type == GSM_L1_PDCH_PARAM_REQ && last.pdch_param.has_power);
	assert(last.pdch_param.timing_advance == GSM_L1_PDCH_TA_KEEP);
	assert(last.pdch_param.tx_power == GSM_L1_PDCH_POWER_KEEP);
	assert(p->alpha == 5 && !memcmp(p->gamma, msg.power.gamma, 8) && p->cell_alpha == 6);
	assert(p->t_avg_w == 13 && p->t_avg_t == 9 && p->pb == 3 && p->pc_meas_chan == 1 && p->n_avg_i == 4);
	assert(!submit(L1CTL_PARAM_REQ, &msg, sizeof(msg) - sizeof(msg.power)));
	assert(!last.pdch_param.has_power);

	struct {
		struct l1ctl_info_ul ul;
		struct l1ctl_par_req req;
		struct osmo_l1ctl_packet_ptcch ptcch;
	} __attribute__((packed)) index = {
	        .ul.chan_nr = CHAN_PDCH, .req = {.ta = INPROC_TA_KEEP, .tx_power = INPROC_POWER_KEEP},
	        .ptcch = {.index = 9, .tn = 6, .wide = 1}};

	assert(!submit(L1CTL_PARAM_REQ, &index, sizeof(index)));
	assert(last.type == GSM_L1_PDCH_PARAM_REQ && last.pdch_param.has_ptcch && !last.pdch_param.has_power);
	assert(last.pdch_param.timing_advance == GSM_L1_PDCH_TA_KEEP);
	assert(last.pdch_param.tx_power == GSM_L1_PDCH_POWER_KEEP);
	assert(last.pdch_param.ptcch.index == 9 && last.pdch_param.ptcch.tn == 6 && last.pdch_param.ptcch.wide);
}

/* An uplink block of the packet channel: a coding scheme's length, or the octets of access bursts. */
static void uplink_blocks(void) {
	struct {
		struct l1ctl_gprs_ul_block_req req;
		uint8_t data[60];
	} __attribute__((packed)) msg = {.req.hdr = {.fn = htonl(3193), .tn = 2}, .data = {0x7f, 0x05}};

	for (size_t len = 0; len < sizeof(msg.data); len++) {
		bool ok = len == 1 || len == 2 || len == 23 || len == 34 || len == 40 || len == 54;
		unsigned before = requests;

		assert(submit(L1CTL_GPRS_UL_BLOCK_REQ, &msg, sizeof(msg.req) + len) == (ok ? 0 : -EINVAL));
		assert(requests == before + ok);
		if (ok)
			assert(last.type == GSM_L1_PDCH_UL_REQ && last.pdch_ul.len == len && last.pdch_ul.tn == 2 &&
			       last.pdch_ul.fn == 3193 && last.pdch_ul.block[0] == 0x7f);
	}
}

/* A step reaches layer 1 whole, and on the new cell a reset is a real one: layer 1 hasn't read
 * that cell's BCCH, so the search that follows can't be answered without one. */
static void handover(void) {
	const struct l1ctl_reset full = {.type = L1CTL_RES_T_FULL};
	struct osmo_l1ctl_handover h = {
		.step = GSM_L1_HANDOVER_SYNC, .arfcn = 600 | ARFCN_PCS, .bsic = 21, .timeout_frames = 867};
	const struct gsm_l1_msg found = {.type = GSM_L1_FBSB_CONF};

	assert(!handover_from_l23(&h) && last.type == GSM_L1_HANDOVER_REQ);
	assert(last.handover.step == GSM_L1_HANDOVER_SYNC && last.handover.cell.band == GSM_L1_BAND_PCS1900);
	assert(last.handover.cell.arfcn == 600 && last.handover.bsic == 21 && last.handover.timeout_frames == 867);
	h = (struct osmo_l1ctl_handover){.step = GSM_L1_HANDOVER_ACCESS, .reference = 9, .until_advance = true};
	assert(!handover_from_l23(&h) && last.handover.reference == 9 && last.handover.until_advance);
	h = (struct osmo_l1ctl_handover){.step = GSM_L1_HANDOVER_ADVANCE, .timing_advance = 7};
	assert(!handover_from_l23(&h) && last.handover.timing_advance == 7);
	assert(!submit(L1CTL_RESET_REQ, &full, sizeof(full)) && last.type == GSM_L1_RESET_REQ && !reset_held);

	h.step = GSM_L1_HANDOVER_RETURN;
	assert(!handover_from_l23(&h));
	assert(!submit(L1CTL_RESET_REQ, &full, sizeof(full)) && reset_held);
	reset_held = false;
	held_resets = 0;

	h = (struct osmo_l1ctl_handover){.step = GSM_L1_HANDOVER_SYNC, .arfcn = 62};
	assert(!handover_from_l23(&h));
	on_ind(NULL, &found);
	assert(!handed_over);
	assert(!submit(L1CTL_RESET_REQ, &full, sizeof(full)) && reset_held);
	reset_held = false;
	held_resets = 0;

	h.arfcn = 300; /* no such channel */
	assert(handover_from_l23(&h) == -EINVAL);
	h.arfcn = 62;
	refusal = -EPERM;
	assert(handover_from_l23(&h) == -EPERM && !handed_over);
	refusal = 0;

	const struct gsm_l1_msg neighbour = {.type = GSM_L1_NEIGH_ID_IND,
		.neigh_id = {.cell = {.band = GSM_L1_BAND_PCS1900, .arfcn = 600}, .bsic = 33}};

	on_ind(NULL, &neighbour);
	assert(identified.arfcn == (600 | ARFCN_PCS) && identified.bsic == 33);
}

/* RLC/MAC gets a block's bit error rate (TS 45.008 8.2.4 grades it) whole, however bad the block. */
static void downlink_blocks(void) {
	pdch.tn = 2;
	static const struct { uint16_t errors, ber10k; } want[] = {{0, 0}, {1, 21}, {5, 109}, {60, 1315}, {456, 10000}};

	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		struct gsm_l1_msg ind = {.type = GSM_L1_PDCH_DL_IND,
		                         .pdch_dl = {.fn = 3180, .tn = 2, .len = 23, .num_biterr = want[i].errors}};

		block_ber10k = 0xffff;
		on_ind(NULL, &ind);
		assert(block_ber10k == want[i].ber10k);
	}
	pdch.tn = GSM_L1_PDCH_NONE;
}

static int configure(uint8_t type, uint8_t mask, uint8_t usf, uint32_t start_fn) {
	uint8_t buf[sizeof(struct l1ctl_gprs_ul_tbf_cfg_req) + sizeof(struct osmo_l1ctl_usf)];
	struct l1ctl_gprs_ul_tbf_cfg_req *req = (void *)buf;

	memset(buf, 0xff, sizeof(buf));
	*req = (struct l1ctl_gprs_ul_tbf_cfg_req){.tbf_ref = 1, .slotmask = mask, .start_fn = htonl(start_fn)};
	if (mask)
		buf[sizeof(*req) + 7] = usf;
	return submit(type, buf, type == L1CTL_GPRS_UL_TBF_CFG_REQ ? sizeof(buf) : sizeof(*req));
}
#define UL L1CTL_GPRS_UL_TBF_CFG_REQ
#define DL L1CTL_GPRS_DL_TBF_CFG_REQ
#define TS7 0x80
#define NOW UINT32_MAX

static int extra(const void *data, size_t n) {
	uint8_t buf[sizeof(struct l1ctl_info_ul) + sizeof(struct l1ctl_par_req) +
	            sizeof(struct osmo_l1ctl_packet_assignment)] = {CHAN_PDCH};
	const size_t head = sizeof(struct l1ctl_info_ul) + sizeof(struct l1ctl_par_req);

	memcpy(buf + head, data, n);
	return submit(L1CTL_PARAM_REQ, buf, head + n);
}

static int announce(struct osmo_l1ctl_packet_assignment a) { return extra(&a, sizeof(a)); }

static int params_from(uint32_t start_fn) { return extra(&start_fn, sizeof(start_fn)); }

static int order_index(uint8_t index) {
	return extra(&(struct osmo_l1ctl_packet_ptcch){.index = index, .tn = 7},
	             sizeof(struct osmo_l1ctl_packet_ptcch));
}

static void release_channel(void) {
	uint8_t release[sizeof(struct l1ctl_info_ul)] = {CHAN_PDCH};

	assert(!submit(L1CTL_DM_REL_REQ, release, sizeof(release)));
	assert(last.pdch_req.tn == GSM_L1_PDCH_NONE && pdch.tn == GSM_L1_PDCH_NONE);
}

static void establish(uint32_t fn) {
	uint8_t est[sizeof(struct l1ctl_info_ul) + sizeof(struct l1ctl_dm_est_req)] = {CHAN_PDCH | 7};
	struct l1ctl_dm_est_req *req = (void *)(est + sizeof(struct l1ctl_info_ul));

	req->tsc = 3;
	req->h0.band_arfcn = htons(512);
	release_channel();
	assert(!submit(L1CTL_DM_EST_REQ, est, sizeof(est)));
	frame = fn;
}

static void is_order(const struct gsm_l1_msg *m, uint16_t arfcn, int usf, uint32_t start_fn, bool changes) {
	assert(m->type == GSM_L1_PDCH_REQ && m->pdch_req.tn == 7 && m->pdch_req.uplink);
	assert(m->pdch_req.assignment.carrier.arfcn == arfcn);
	assert(usf < 0 ? !m->pdch_req.usf_assigned : m->pdch_req.usf_assigned && m->pdch_req.usf == usf);
	assert(m->pdch_req.start_fn == start_fn && m->pdch_req.changes == changes);
}

/* A new uplink allocation on another carrier: nothing changes before its frame. */
static void change_at_start(uint32_t fn) {
	const uint32_t start = (fn + 26) % GSM_L1_HYPERFRAME;

	establish(fn);
	assert(!configure(UL, TS7, 2, NOW));
	is_order(&last, 512, 2, NOW, false);
	assert(!announce((struct osmo_l1ctl_packet_assignment){.start_fn = start, .moves = 1, .has_carriers = 1,
	                                                       .tsc = 5, .n = 1, .ma = {600}}));
	assert(!params_from(start) && !order_index(4));
	assert(last.pdch_param.starts && last.pdch_param.start_fn == start);
	assert(!configure(UL, TS7, 6, start));
	is_order(&last, 600, 6, start, false);
	assert(last.pdch_req.tsc == 5);
	assert(!params_from(NOW) && !order_index(5));
	assert(!last.pdch_param.starts);
	/* the same again when the TBF runs: nothing new */
	unsigned before = requests;
	assert(!configure(UL, TS7, 6, start) && requests == before);

	/* A downlink TBF without a starting time in between begins on the channel as it is. */
	frame = (fn + 20) % GSM_L1_HYPERFRAME;
	assert(!configure(DL, TS7, 0, NOW));
	is_order(&before_last, 512, 2, NOW, true);
	assert(before_last.pdch_req.change_fn == start && before_last.pdch_req.tsc == 3);
	is_order(&last, 600, 6, start, false);
	/* and once the frame has come, everything is the new channel's */
	frame = start;
	assert(!configure(DL, 0, 0, NOW));
	is_order(&last, 600, 6, NOW, false);
	/* without a TBF it waits for a poll that is due, until the release */
	assert(!configure(UL, 0, 0, NOW));
	is_order(&last, 600, -1, NOW, false);
	uint8_t poll[sizeof(struct l1ctl_gprs_ul_block_req) + 23] = {0};
	((struct l1ctl_gprs_ul_block_req *)poll)->hdr.tn = 7;
	assert(!submit(L1CTL_GPRS_UL_BLOCK_REQ, poll, sizeof(poll)) && last.type == GSM_L1_PDCH_UL_REQ);
	release_channel();
}

/* The uplink TBF ends while a downlink one is to start: the channel stays for the poll. */
static void end_before_start(void) {
	establish(1000);
	assert(!configure(UL, TS7, 2, NOW));
	unsigned before = requests;
	assert(!announce((struct osmo_l1ctl_packet_assignment){.start_fn = 1026, .has_carriers = 1, .tsc = 3,
	                                                       .n = 1, .ma = {512}}));
	assert(!configure(DL, TS7, 0, 1026));
	assert(requests == before); /* layer 1 receives already */
	assert(!configure(UL, 0, 0, NOW));
	is_order(&before_last, 512, -1, NOW, true); /* what waits for the start still does */
	is_order(&last, 512, -1, 1026, false);
	/* The downlink TBF goes as well before it starts: nothing waits any more. */
	assert(!configure(DL, 0, 0, NOW));
	is_order(&last, 512, -1, NOW, false);
}

/* A change that is called off: the channel goes on as it is. */
static void change_cancelled(void) {
	establish(1000);
	assert(!configure(DL, TS7, 0, NOW));
	assert(!configure(UL, TS7, 2, 1026));
	is_order(&last, 512, 2, 1026, false);
	assert(!configure(UL, 0, 0, NOW));
	is_order(&last, 512, -1, NOW, false);
	assert(!pdch_changes);
}

/* Two changes: both wait for the later one's frame. */
static void two_changes(uint32_t first, uint32_t second) {
	establish(1000);
	assert(!configure(UL, TS7, 2, NOW));
	assert(!configure(UL, TS7, 6, first));
	assert(!configure(DL, TS7, 0, second));
	is_order(&last, 512, 6, first > second ? first : second, false);
}

/* Carriers that aren't those of the TBF that goes on, and those that can't be tuned to. */
static void refused_carriers(void) {
	struct osmo_l1ctl_packet_assignment a = {.start_fn = 1026, .has_carriers = 1, .tsc = 3, .n = 1, .ma = {600}};

	establish(1000);
	assert(!configure(DL, TS7, 0, NOW));
	unsigned before = requests;
	assert(announce(a) == -EBUSY);
	a.ma[0] = 512;
	a.tsc = 4;
	assert(announce(a) == -EBUSY);
	a.tsc = 3;
	a.hopping = 1; /* the BCCH's ARFCN, but hopping */
	assert(announce(a) == -EBUSY);
	a.moves = 1;
	a.n = 0;
	assert(announce(a) == -EINVAL);
	a.n = 65;
	assert(announce(a) == -EINVAL);
	a.n = 2;
	a.ma[1] = 5; /* another band */
	assert(announce(a) == -EINVAL);
	assert(requests == before);
	/* A refused one leaves no carriers for the next configuration. */
	assert(!configure(UL, TS7, 2, 1026));
	is_order(&last, 512, 2, 1026, false);
	a = (struct osmo_l1ctl_packet_assignment){.start_fn = 1052, .moves = 1, .has_carriers = 1, .hopping = 1,
	                                          .tsc = 1, .hsn = 9, .maio = 1, .n = 2, .ma = {600, 610}};
	assert(!announce(a) && !configure(UL, TS7, 3, 1052));
	assert(last.pdch_req.assignment.count == 2 && last.pdch_req.assignment.hsn == 9 &&
	       last.pdch_req.assignment.maio == 1 && last.pdch_req.assignment.ma[1] == 610 &&
	       last.pdch_req.tsc == 1);
	establish(1000);
	assert(!pdch_changes && !ordered.on);
}

int main(void) {
	radio_up = true;
	struct l1ctl_ccch_mode_req ccch = {.ccch_mode = 1};
	refusal = -ENOBUFS;
	assert(submit(L1CTL_CCCH_MODE_REQ, &ccch, sizeof(ccch)) == refusal);
	assert(!confirmations);
	refusal = 0;
	assert(!submit(L1CTL_CCCH_MODE_REQ, &ccch, sizeof(ccch)));
	assert(confirmations == 1);

	uint8_t est[sizeof(struct l1ctl_info_ul) + sizeof(struct l1ctl_dm_est_req)] = {CHAN_PDCH | 2};
	struct l1ctl_dm_est_req *req = (void *)(est + sizeof(struct l1ctl_info_ul));
	req->tsc = 3;
	req->h0.band_arfcn = htons(512);
	refusal = -ENOBUFS;
	assert(submit(L1CTL_DM_EST_REQ, est, sizeof(est)) == refusal);
	assert(pdch.tn == GSM_L1_PDCH_NONE);
	refusal = 0;
	assert(!submit(L1CTL_DM_EST_REQ, est, sizeof(est)));
	assert(pdch.tn == 2 && pdch.tsc == 3);
	/* A poll at a starting time comes before any TBF: its block is asked for from here on. */
	assert(last.type == GSM_L1_PDCH_REQ && last.pdch_req.uplink && !last.pdch_req.usf_assigned);
	uplink_blocks();

	struct l1ctl_gprs_ul_tbf_cfg_req ul = {.slotmask = 4, .tbf_ref = 5};
	assert(!submit(L1CTL_GPRS_UL_TBF_CFG_REQ, &ul, sizeof(ul)));
	ul.slotmask = 128;
	ul.tbf_ref = 7;
	refusal = -ENOBUFS;
	assert(submit(L1CTL_GPRS_UL_TBF_CFG_REQ, &ul, sizeof(ul)) == refusal);
	assert(pdch.tn == 2 && pdch.ul == 4 && pdch.ref == 5);
	assert(submit(L1CTL_DM_REL_REQ, est, sizeof(struct l1ctl_info_ul)) == refusal);
	assert(pdch.tn == 2 && pdch.ul == 4);
	refusal = 0;
	unsigned before = requests;
	struct l1ctl_gprs_dl_tbf_cfg_req dl = {.slotmask = 20};
	assert(submit(L1CTL_GPRS_DL_TBF_CFG_REQ, &dl, sizeof(dl)) == -ENOTSUP);
	dl.slotmask = 16;
	assert(submit(L1CTL_GPRS_DL_TBF_CFG_REQ, &dl, sizeof(dl)) == -ENOTSUP);
	assert(requests == before && !pdch.dl);
	assert(!submit(L1CTL_GPRS_UL_TBF_CFG_REQ, &ul, sizeof(ul)));
	assert(pdch.tn == 7 && last.pdch_req.tn == 7 && pdch.ref == 7);
	assert(!submit(L1CTL_DM_REL_REQ, est, sizeof(struct l1ctl_info_ul)));
	assert(pdch.tn == GSM_L1_PDCH_NONE && !pdch.ul);
	change_at_start(1000);
	change_at_start(GSM_L1_HYPERFRAME - 10);
	end_before_start();
	change_cancelled();
	two_changes(1026, 1039);
	two_changes(1039, 1026);
	refused_carriers();
	release_channel();

	uint8_t pin[13] = {0xa0, 0x20, 0, 1, 8};
	assert(!submit(L1CTL_SIM_REQ, pin, sizeof(pin)));
	assert(verified == 1 && confirmations == 2 && told == SIEGSM_PIN_OK && !told_tries);
	channel_orders();
	power_parameters();
	downlink_blocks();
	pin_counter();
	puk_counter();
	pin_gone();
	system_information();
	handover();
	return 0;
}

bool gsm_l1_pm_channel(const struct gsm_l1_channel *c) {
	(void)c;
	abort();
}

bool gsm_l1_camped(struct gsm_l1_channel *cell, uint8_t *bsic, uint32_t *fn, int16_t *freq_err) {
	*cell = camped;
	(void)bsic;
	(void)freq_err;
	if (fn)
		*fn = frame;
	return true;
}

void gsm_l1_pdch_trace(struct gsm_l1_pdch_trace *out) { memset(out, 0, sizeof(*out)); }
