/* SPDX-License-Identifier: MIT */
/*
 * The PACKET CONTROL ACKNOWLEDGEMENT's format and when it goes out (patches/rlcmac-control-ack.patch):
 * a cell that has no timing advance yet polls in the assignment and measures the access bursts.
 * test_packet_ack <CONTROL_ACK_TYPE> <ACCESS_BURST_TYPE> <assignment: poll, late or none; or uplink; or
 * quality: what the channel quality reports carry, patches/rlcmac-channel-quality.patch>
 */
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/talloc.h>
#include <osmocom/gprs/rlcmac/csn1_defs.h>
#include <osmocom/gprs/rlcmac/rlcmac.h>
#include <osmocom/gprs/rlcmac/rlcmac_dec.h>
#include <osmocom/gprs/rlcmac/rlcmac_prim.h>
#include <osmocom/gprs/rlcmac/types.h>

#define OUR_TLLI 0x782f1988u
#define TS       7u
#define DL_TFI   5u
#define CCCH     6370u
#define START    6409u /* 13 x 493: a block's first frame */
#define KEEP     0xffu

static unsigned established, sent;
static uint8_t block[64], block_len, advance = KEEP, established_ta;
static uint8_t alpha, gammas[8];
static uint8_t cell[6];

void osmo_l23_packet_ta(uint8_t ta) { advance = ta; }

void osmo_l23_packet_power(uint8_t a, const uint8_t gamma[8]) {
	alpha = a;
	memcpy(gammas, gamma, sizeof(gammas));
}

void osmo_l23_packet_cell_power(uint8_t a, uint8_t w, uint8_t t, uint8_t pb, uint8_t chan,
                                uint8_t n_avg_i) {
	memcpy(cell, (uint8_t[]){a, w, t, pb, chan, n_avg_i}, sizeof(cell));
}

static uint8_t c_value = 37, sign_var = 11, levels[8] = {0xff, 3, 0xff, 0xff, 0, 0xff, 0xff, 15};

void osmo_l23_packet_quality(uint8_t *c, uint8_t *var, uint8_t i_level[8]) {
	*c = c_value;
	*var = sign_var;
	memcpy(i_level, levels, sizeof(levels));
}

static bool power_is(uint8_t a, uint8_t tn, uint8_t gamma) {
	for (unsigned i = 0; i < 8; i++)
		if (gammas[i] != (i == tn ? gamma : KEEP))
			return false;
	return alpha == a;
}

static int up_cb(struct osmo_gprs_rlcmac_prim *prim, void *data) {
	(void)prim;
	(void)data;
	return 0;
}

static int down_cb(struct osmo_gprs_rlcmac_prim *prim, void *data) {
	(void)data;
	if (prim->oph.sap != OSMO_GPRS_RLCMAC_SAP_L1CTL)
		return 0;
	if (OSMO_PRIM_HDR(&prim->oph) == OSMO_PRIM(OSMO_GPRS_RLCMAC_L1CTL_PDCH_ESTABLISH, PRIM_OP_REQUEST)) {
		established++;
		established_ta = prim->l1ctl.pdch_est_req.ta;
	}
	if (OSMO_PRIM_HDR(&prim->oph) == OSMO_PRIM(OSMO_GPRS_RLCMAC_L1CTL_PDCH_DATA, PRIM_OP_REQUEST)) {
		sent++;
		block_len = prim->l1ctl.pdch_data_req.data_len;
		assert(prim->l1ctl.pdch_data_req.ts_nr == TS && block_len <= sizeof(block));
		memcpy(block, prim->l1ctl.pdch_data_req.data, block_len);
	}
	return 0;
}

static void lower_up(struct osmo_gprs_rlcmac_prim *prim) {
	(void)osmo_gprs_rlcmac_prim_lower_up(prim);
}

/* The uplink block at fn is ours: what goes out, in octets (0: nothing). */
static unsigned rts(uint32_t fn) {
	sent = block_len = 0;
	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(TS, fn, 7));
	assert(sent <= 1);
	return block_len;
}

static uint8_t *out;
static unsigned bit;

static void put(uint32_t value, unsigned bits) {
	while (bits--) {
		out[bit / 8] = (uint8_t)((out[bit / 8] & ~(0x80u >> bit % 8)) |
		                         ((value >> bits & 1) ? 0x80u >> bit % 8 : 0));
		bit++;
	}
}

static void si13(unsigned control_ack_type, unsigned access_burst_type) {
	uint8_t si[23] = {0x01, 0x06, 0x00};

	memset(si + 3, 0x2b, sizeof(si) - 3);
	out = si;
	bit = 24;
	put(1, 1); /* H: the padding's first bit is 0 */
	put(0, 3 + 4 + 1 + 1); /* no SI13 position, no mobile allocation, no PBCCH */
	put(1, 8);
	put(0, 1);
	put(6, 3);
	put(0, 2 + 2);
	put(5, 3);
	put(4, 3);
	put(2, 3);
	put(access_burst_type, 1);
	put(control_ack_type, 1);
	put(15, 4);
	put(0, 1 + 1);
	put(6, 4);  /* ALPHA */
	put(13, 5); /* T_AVG_W */
	put(9, 5);  /* T_AVG_T */
	put(1, 1);  /* PC_MEAS_CHAN */
	put(3, 4);  /* N_AVG_I */
	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(6300, si));
	assert(!memcmp(cell, (uint8_t[]){6, 13, 9, 0, 1, 3}, sizeof(cell)));
}

/* A downlink IMMEDIATE ASSIGNMENT without a valid advance. */
static void assign(bool polling, bool starting_time, uint32_t start) {
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x30, 0x0f, 0x02, 0x00, 0x7d, 0x9a, 0x88, 17, 0x00};

	memset(ia + 12, 0x2b, sizeof(ia) - 12);
	out = ia;
	bit = 96;
	put(13, 4);
	put(OUR_TLLI, 32);
	put(1, 1);
	put(DL_TFI, 5);
	put(0, 1);
	put(1, 1);
	put(4, 4);  /* ALPHA */
	put(11, 5); /* GAMMA */
	put(polling, 1);
	put(0, 1); /* TA_VALID */
	put(0, 1);
	put(starting_time, 1);
	if (starting_time) {
		put(start / 1326 % 32, 5);
		put(start % 51, 6);
		put(start % 26, 5);
	}
	put(0, 1);
	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(CCCH, ia));
	assert(established == 1 && established_ta == KEEP && power_is(4, TS, 11));
}

static void pacch(RlcMacDownlink_t *msg, uint8_t type, uint32_t fn) {
	uint8_t data[23];
	struct bitvec v = {.data = data, .data_len = sizeof(data)};

	memset(data, 0x2b, sizeof(data));
	msg->PAYLOAD_TYPE = 1;
	msg->USF = 7;
	msg->u.MESSAGE_TYPE = type;
	assert(osmo_gprs_rlcmac_encode_downlink(&v, msg) == 0);
	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, fn, 0, 0, 0, data, sizeof(data)));
}

static uint8_t advance_at(uint32_t fn, uint8_t ta) {
	RlcMacDownlink_t msg = {0};
	Packet_Power_Control_Timing_Advance_t *m = &msg.u.Packet_Power_Control_Timing_Advance;

	m->ID.u.Global_TFI.UnionType = 1;
	m->ID.u.Global_TFI.u.DOWNLINK_TFI = DL_TFI;
	m->u.GlobalTimingAndPower.Global_Packet_Timing_Advance.Exist_TIMING_ADVANCE_VALUE = 1;
	m->u.GlobalTimingAndPower.Global_Packet_Timing_Advance.TIMING_ADVANCE_VALUE = ta;
	m->u.GlobalTimingAndPower.Power_Control_Parameters.ALPHA = 9;
	m->u.GlobalTimingAndPower.Power_Control_Parameters.Slot[TS].Exist = 1;
	m->u.GlobalTimingAndPower.Power_Control_Parameters.Slot[TS].GAMMA_TN = 21;
	advance = KEEP;
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_POWER_CONTROL_TIMING_ADVANCE, fn);
	return advance;
}

/* PACKET POLLING REQUEST, whose RRBP names the block 13 frames on. */
static unsigned polled(uint32_t tlli, bool as_block, uint32_t fn) {
	RlcMacDownlink_t msg = {.SP = 1, .RRBP = 0};
	Packet_Polling_Request_t *m = &msg.u.Packet_Polling_Request;

	m->ID.UnionType = 1;
	m->ID.u.TLLI = tlli;
	m->TYPE_OF_ACK = as_block;
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_POLLING_REQ, fn);
	return rts(fn + 13);
}

static bool access_bursts(bool eleven_bits) {
	return eleven_bits ? block_len == 2 && block[0] == 0xfc && block[1] == 0x07
	                   : block_len == 1 && block[0] == 0x7f;
}

static bool control_block(void) {
	RlcMacUplink_t ul = {0};
	struct bitvec v = {.data = block, .data_len = block_len};

	return block_len == 23 && osmo_gprs_rlcmac_decode_uplink(&v, &ul) == 0 &&
	       ul.u.MESSAGE_TYPE == OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_CONTROL_ACK &&
	       ul.u.Packet_Control_Acknowledgement.TLLI == OUR_TLLI &&
	       ul.u.Packet_Control_Acknowledgement.CTRL_ACK == 3;
}

static void send_llc(void) {
	static uint8_t llc[] = {0x01, 0xc0, 0x00, 0x08, 0x01, 0x01, 0xd5, 0x71, 0x00, 0x00};
	struct osmo_gprs_rlcmac_prim *prim = osmo_gprs_rlcmac_prim_alloc_grr_unitdata_req(OUR_TLLI, llc, sizeof(llc));

	prim->grr.unitdata_req.sapi = OSMO_GPRS_RLCMAC_LLC_SAPI_SNDCP3;
	prim->grr.unitdata_req.radio_prio = 1;
	assert(osmo_gprs_rlcmac_prim_upper_down(prim) == 0);
}

/* The PACKET RESOURCE REQUEST of a two-phase access has no SIGN_VAR (TS 44.060 11.2.16). */
static void resource_request(void) {
	RlcMacUplink_t ul = {0};
	struct bitvec v = {.data = block, .data_len = block_len};
	const Packet_Resource_Request_t *req = &ul.u.Packet_Resource_Request;

	assert(osmo_gprs_rlcmac_decode_uplink(&v, &ul) == 0);
	assert(ul.u.MESSAGE_TYPE == OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_RESOURCE_REQUEST);
	assert(req->C_VALUE == c_value && !req->Exist_SIGN_VAR);
	for (unsigned i = 0; i < 8; i++)
		assert(req->I_LEVEL_TN[i].Exist == (levels[i] != 0xff) &&
		       (levels[i] == 0xff || req->I_LEVEL_TN[i].I_LEVEL == levels[i]));
}

/* A downlink data block for tfi with a bit error rate in 1/10000; poll: the answer at fn + 13. */
static void data_block(uint32_t fn, uint8_t tfi, uint8_t bsn, unsigned ber10k, bool poll) {
	uint8_t data[23] = {(uint8_t)(poll ? 0x0f : 0x07), (uint8_t)(tfi << 1), (uint8_t)(bsn << 1 | 1)};

	memset(data + 3, 0x2b, sizeof(data) - 3);
	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, fn, 0, ber10k, 0, data, sizeof(data)));
}

static uint8_t reported_rxqual(uint32_t fn) {
	RlcMacUplink_t ul = {0};
	struct bitvec v = {.data = block, .data_len = 23};
	const Channel_Quality_Report_t *r = &ul.u.Packet_Downlink_Ack_Nack.Channel_Quality_Report;

	assert(rts(fn) == 23 && osmo_gprs_rlcmac_decode_uplink(&v, &ul) == 0);
	assert(ul.u.MESSAGE_TYPE == OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_DOWNLINK_ACK_NACK);
	assert(r->C_VALUE == c_value && r->SIGN_VAR == sign_var);
	for (unsigned i = 0; i < 8; i++)
		assert(r->Slot[i].Exist == (levels[i] != 0xff) &&
		       (levels[i] == 0xff || r->Slot[i].I_LEVEL_TN == levels[i]));
	return r->RXQUAL;
}

/* RXQUAL is the mean of the blocks of our own TFI since the last report. */
static void quality(void) {
	static const struct { unsigned ber10k; uint8_t rxqual; } want[] = {
	        {0, 0}, {19, 0}, {20, 1}, {40, 2}, {80, 3}, {160, 4}, {320, 5}, {640, 6}, {1279, 6}, {1280, 7}, {5000, 7}};
	uint32_t fn = START;
	uint8_t bsn = 0;

	assign(false, false, 0);
	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++, fn += 26) {
		data_block(fn, DL_TFI, bsn++, 0, false);
		data_block(fn + 4, DL_TFI + 1, 0, 9000, false);
		data_block(fn + 8, DL_TFI, bsn++, 2 * want[i].ber10k, true);
		c_value++;
		sign_var--;
		assert(reported_rxqual(fn + 21) == want[i].rxqual);
	}
}

/* The poll of a final PACKET UPLINK ACK/NACK with TBF_EST and data waiting (TS 44.060 9.3.2.4.2): a
 * new TBF is asked for with CTRL_ACK 0 where access bursts are the format, else in the block. */
static void uplink(bool as_block, bool eleven) {
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x10, 0x0f, 0x02, 0x00, 0x78, 0x25, 0xa0, 33, 0x00,
	                  0xc0, 0x09, 0x10, 0xab, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b};
	RlcMacDownlink_t msg = {0};
	Packet_Uplink_Assignment_t *a = &msg.u.Packet_Uplink_Assignment;
	PUA_GPRS_t *g = &a->u.PUA_GPRS_Struct;
	uint32_t fn = 6448; /* 13 x 496 */

	send_llc();
	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(6381, ia));
	assert(established == 1 && established_ta == 33);
	assert(rts(6391) == 23);
	resource_request();
	a->ID.UnionType = 1;
	a->ID.u.TLLI = OUR_TLLI;
	g->UnionType = 1;
	g->u.Dynamic_Allocation.Exist_UPLINK_TFI_ASSIGNMENT = 1;
	g->u.Dynamic_Allocation.UPLINK_TFI_ASSIGNMENT = 9;
	g->u.Dynamic_Allocation.UnionType = 1;
	g->u.Dynamic_Allocation.u.Timeslot_Allocation_Power_Ctrl_Param.ALPHA = 2;
	g->u.Dynamic_Allocation.u.Timeslot_Allocation_Power_Ctrl_Param.Slot[TS].Exist = 1;
	g->u.Dynamic_Allocation.u.Timeslot_Allocation_Power_Ctrl_Param.Slot[TS].USF_TN = 2;
	g->u.Dynamic_Allocation.u.Timeslot_Allocation_Power_Ctrl_Param.Slot[TS].GAMMA_TN = 13;
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ASSIGNMENT, 6422);
	assert(power_is(2, TS, 13));

	sent = block_len = 0;
	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(TS, fn, 2));
	assert(block_len >= 23 && (block[0] & 0xc0) == 0); /* its only data block */
	send_llc();

	msg = (RlcMacDownlink_t){.SP = 1, .RRBP = 0};
	Packet_Uplink_Ack_Nack_t *ack = &msg.u.Packet_Uplink_Ack_Nack;
	PU_AckNack_GPRS_t *n = &ack->u.PU_AckNack_GPRS_Struct;

	ack->UPLINK_TFI = 9;
	n->Ack_Nack_Description.FINAL_ACK_INDICATION = 1;
	n->Ack_Nack_Description.STARTING_SEQUENCE_NUMBER = 1;
	n->Ack_Nack_Description.RECEIVED_BLOCK_BITMAP[7] = 1;
	n->Common_Uplink_Ack_Nack_Data.Exist_Power_Control_Parameters = 1;
	n->Common_Uplink_Ack_Nack_Data.Power_Control_Parameters.ALPHA = 7;
	n->Common_Uplink_Ack_Nack_Data.Power_Control_Parameters.Slot[TS].Exist = 1;
	n->Common_Uplink_Ack_Nack_Data.Power_Control_Parameters.Slot[TS].GAMMA_TN = 3;
	n->Exist_AdditionsR99 = 1;
	n->AdditionsR99.TBF_EST = 1;
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ACK_NACK, fn + 13);
	assert(power_is(7, TS, 3));

	assert(rts(fn + 26));
	if (as_block) {
		RlcMacUplink_t ul = {0};
		struct bitvec v = {.data = block, .data_len = block_len};

		assert(block_len == 23 && osmo_gprs_rlcmac_decode_uplink(&v, &ul) == 0);
		assert(ul.u.MESSAGE_TYPE == OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_RESOURCE_REQUEST);
	} else if (eleven) {
		assert(block_len == 2 && block[0] == 0xfc && block[1] == 0x04);
	} else {
		assert(block_len == 1 && block[0] == 0x7c);
	}
	assert(!rts(fn + 30)); /* asked for once */
}

int main(int argc, char **argv) {
	static const struct log_info_cat cats[] = {
	        {.name = "DRLCMAC", .enabled = 1, .loglevel = LOGL_NOTICE}};
	static const struct log_info logs = {.cat = cats, .num_cat = 1};
	struct osmo_gprs_rlcmac_prim *prim;

	assert(argc == 4);
	bool as_block = atoi(argv[1]), eleven = atoi(argv[2]);

	osmo_init_logging2(talloc_named_const(NULL, 1, "packet_ack"), &logs);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_RLCMAC, 0);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_TBFUL, 0);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_TBFDL, 0);
	assert(osmo_gprs_rlcmac_init(OSMO_GPRS_RLCMAC_LOCATION_MS) == 0);
	osmo_gprs_rlcmac_prim_set_up_cb(up_cb, NULL);
	osmo_gprs_rlcmac_prim_set_down_cb(down_cb, NULL);
	prim = osmo_gprs_rlcmac_prim_alloc_gmmrr_assign_req(0xffffffffu, OUR_TLLI);
	assert(osmo_gprs_rlcmac_prim_upper_down(prim) == 0);

	si13(as_block, eleven);
	/* Update via PACCH, including the access and acknowledgement formats
	 * exercised by the assignments below. */
	static RlcMacDownlink_t psi;
	psi.u.PSI13.MESSAGE_TYPE = OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_SYSTEM_INFO_13;
	PBCCH_Not_present_t *p = &psi.u.PSI13.u.PBCCH_Not_present;
	p->GPRS_Cell_Options.ACCESS_BURST_TYPE = eleven;
	p->GPRS_Cell_Options.CONTROL_ACK_TYPE = as_block;
	p->GPRS_Cell_Options.BS_CV_MAX = 15;
	p->GPRS_Power_Control_Parameters.ALPHA = 5;
	p->GPRS_Power_Control_Parameters.T_AVG_W = 9;
	p->GPRS_Power_Control_Parameters.T_AVG_T = 7;
	p->GPRS_Power_Control_Parameters.N_AVG_I = 4;
	pacch(&psi, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_SYSTEM_INFO_13, 6318);
	assert(!memcmp(cell, (uint8_t[]){5, 9, 7, 0, 0, 4}, sizeof(cell)));
	if (!strcmp(argv[3], "uplink")) {
		uplink(as_block, eleven);
		return 0;
	}
	if (!strcmp(argv[3], "quality")) {
		quality();
		return 0;
	}
	if (!strcmp(argv[3], "none")) {
		/* No starting time: the poll is ignored (TS 44.018 3.5.3.1.2) and the TBF runs. */
		assign(true, false, 0);
		for (uint32_t fn = 6383; fn < 6500; fn += 13)
			assert(!rts(fn) && !rts(fn + 4) && !rts(fn + 8));
	} else {
		bool poll = !strcmp(argv[3], "poll");

		assign(poll, true, START);
		assert(!rts(START - 13) && !rts(START - 9) && !rts(START - 5));
		assert(advance_at(START - 9, 20) == KEEP); /* the TBF hasn't begun */
		(void)rts(START);
		if (!poll)
			assert(!block_len);
		else
			assert(as_block ? control_block() : access_bursts(eleven));
		assert(!rts(START + 4));
	}
	/* The network's answer: from here on normal bursts have an advance and a power. */
	assert(advance_at(6513, 20) == 20 && power_is(9, TS, 21));

	/* A PACKET POLLING REQUEST has its own format. */
	assert(polled(OUR_TLLI, false, 6526) && access_bursts(eleven));
	assert(polled(OUR_TLLI, true, 6552) && control_block());
	assert(!polled(OUR_TLLI ^ 1, false, 6578));
	return 0;
}
