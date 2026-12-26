/* SPDX-License-Identifier: MIT */
/* The timing advance of the assignments and of the PACCH's messages, as RLC/MAC hands it on
 * (patches/rlcmac-packet-timing.patch). */
#include <assert.h>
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
#define UL_TFI   9u
#define NO_TA    (-1)

static int established = NO_TA, updated = NO_TA;
static uint32_t fn = 6400;
static uint8_t alpha, gamma_ts; /* the last message's power parameters; 0xff: none */

void osmo_l23_packet_ta(uint8_t ta) {
	updated = ta;
}

void osmo_l23_packet_power(uint8_t a, const uint8_t gamma[8]) {
	alpha = a;
	gamma_ts = gamma[TS];
}

static int index_used = NO_TA; /* 0xff: the procedure ends */
static uint8_t index_tn;

void osmo_l23_packet_ta_index(uint8_t index, uint8_t tn, bool wide) {
	assert(!wide);
	index_used = index;
	index_tn = tn;
}

static int up_cb(struct osmo_gprs_rlcmac_prim *prim, void *data) {
	(void)prim;
	(void)data;
	return 0;
}

static int down_cb(struct osmo_gprs_rlcmac_prim *prim, void *data) {
	(void)data;
	if (prim->oph.sap == OSMO_GPRS_RLCMAC_SAP_L1CTL &&
	    OSMO_PRIM_HDR(&prim->oph) == OSMO_PRIM(OSMO_GPRS_RLCMAC_L1CTL_PDCH_ESTABLISH, PRIM_OP_REQUEST))
		established = prim->l1ctl.pdch_est_req.ta;
	return 0;
}

static void lower_up(struct osmo_gprs_rlcmac_prim *prim) {
	(void)osmo_gprs_rlcmac_prim_lower_up(prim);
}

/* What the message made of the advance; NO_TA without an order. */
static int pacch(RlcMacDownlink_t *msg, uint8_t type) {
	uint8_t data[23];
	struct bitvec v = {.data = data, .data_len = sizeof(data)};

	memset(data, 0x2b, sizeof(data));
	msg->PAYLOAD_TYPE = 1;
	msg->USF = 7;
	msg->u.MESSAGE_TYPE = type;
	assert(osmo_gprs_rlcmac_encode_downlink(&v, msg) == 0);
	updated = NO_TA;
	alpha = gamma_ts = 0xff;
	index_used = NO_TA;
	do
		fn += 4;
	while (fn % 52 == 12); /* the PTCCH's */
	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, fn, 0, 0, 0, data, sizeof(data)));
	return updated;
}

static int power_control(bool downlink, uint8_t tfi, bool both, int ta) {
	RlcMacDownlink_t msg = {0};
	Packet_Power_Control_Timing_Advance_t *m = &msg.u.Packet_Power_Control_Timing_Advance;
	Global_Packet_Timing_Advance_t *g = both ? &m->u.GlobalTimingAndPower.Global_Packet_Timing_Advance
	                                         : &m->u.GlobalTimingOrPower.u.Global_Packet_Timing_Advance;

	m->ID.u.Global_TFI.UnionType = downlink;
	m->ID.u.Global_TFI.u.UPLINK_TFI = tfi;
	m->UnionType = !both;
	g->Exist_TIMING_ADVANCE_VALUE = ta != NO_TA;
	g->TIMING_ADVANCE_VALUE = (uint8_t)ta;
	return pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_POWER_CONTROL_TIMING_ADVANCE);
}

/* Power parameters alone: nothing of theirs is an advance. */
static int power_only(void) {
	RlcMacDownlink_t msg = {0};
	Packet_Power_Control_Timing_Advance_t *m = &msg.u.Packet_Power_Control_Timing_Advance;

	m->ID.u.Global_TFI.UnionType = 1;
	m->ID.u.Global_TFI.u.DOWNLINK_TFI = DL_TFI;
	m->UnionType = 1;
	m->u.GlobalTimingOrPower.UnionType = 1;
	m->u.GlobalTimingOrPower.u.Power_Control_Parameters.ALPHA = 10;
	int got = pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_POWER_CONTROL_TIMING_ADVANCE);

	assert(alpha == 10 && gamma_ts == 0xff);
	return got;
}

static int downlink_assignment(uint32_t tlli, int ta) {
	RlcMacDownlink_t msg = {0};
	Packet_Downlink_Assignment_t *m = &msg.u.Packet_Downlink_Assignment;

	m->ID.UnionType = 1;
	m->ID.u.TLLI = tlli;
	m->TIMESLOT_ALLOCATION = 1;
	m->Packet_Timing_Advance.Exist_TIMING_ADVANCE_VALUE = ta != NO_TA;
	m->Packet_Timing_Advance.TIMING_ADVANCE_VALUE = (uint8_t)ta;
	m->Exist_DOWNLINK_TFI_ASSIGNMENT = 1;
	m->DOWNLINK_TFI_ASSIGNMENT = DL_TFI;
	m->Exist_Power_Control_Parameters = 1;
	m->Power_Control_Parameters.ALPHA = 15; /* reserved: as 10 */
	m->Power_Control_Parameters.Slot[TS].Exist = 1;
	m->Power_Control_Parameters.Slot[TS].GAMMA_TN = 6;
	int got = pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_DOWNLINK_ASSIGNMENT);

	assert(alpha == (tlli == OUR_TLLI ? 10 : 0xff) && gamma_ts == (tlli == OUR_TLLI ? 6 : 0xff));
	return got;
}

static int uplink_assignment(uint32_t tlli, int ta) {
	RlcMacDownlink_t msg = {0};
	Packet_Uplink_Assignment_t *m = &msg.u.Packet_Uplink_Assignment;
	PUA_GPRS_t *g = &m->u.PUA_GPRS_Struct;

	m->ID.UnionType = 1;
	m->ID.u.TLLI = tlli;
	g->Packet_Timing_Advance.Exist_TIMING_ADVANCE_VALUE = ta != NO_TA;
	g->Packet_Timing_Advance.TIMING_ADVANCE_VALUE = (uint8_t)ta;
	g->UnionType = 1;
	g->u.Dynamic_Allocation.Exist_UPLINK_TFI_ASSIGNMENT = 1;
	g->u.Dynamic_Allocation.UPLINK_TFI_ASSIGNMENT = UL_TFI;
	g->u.Dynamic_Allocation.u.Timeslot_Allocation[TS].Exist = 1;
	g->u.Dynamic_Allocation.u.Timeslot_Allocation[TS].USF_TN = 2;
	return pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ASSIGNMENT);
}

static int uplink_ack(uint8_t tfi, int ta) {
	RlcMacDownlink_t msg = {0};
	Packet_Uplink_Ack_Nack_t *m = &msg.u.Packet_Uplink_Ack_Nack;
	Common_Uplink_Ack_Nack_Data_t *c = &m->u.PU_AckNack_GPRS_Struct.Common_Uplink_Ack_Nack_Data;

	m->UPLINK_TFI = tfi;
	c->Exist_Packet_Timing_Advance = ta != NO_TA;
	c->Packet_Timing_Advance.Exist_TIMING_ADVANCE_VALUE = ta != NO_TA;
	c->Packet_Timing_Advance.TIMING_ADVANCE_VALUE = (uint8_t)ta;
	return pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ACK_NACK);
}

static Packet_Timing_Advance_t with_index(int index) {
	return (Packet_Timing_Advance_t){.Exist_IndexAndtimeSlot = index != NO_TA,
	                                 .TIMING_ADVANCE_INDEX = (uint8_t)index,
	                                 .TIMING_ADVANCE_TIMESLOT_NUMBER = TS};
}

/* What the messages make of the timing advance index: NO_TA, unchanged; 0xff, the procedure ends. */
static int assigned_index(bool downlink, int index) {
	RlcMacDownlink_t msg = {0};

	if (downlink) {
		Packet_Downlink_Assignment_t *m = &msg.u.Packet_Downlink_Assignment;

		m->ID.UnionType = 1;
		m->ID.u.TLLI = OUR_TLLI;
		m->TIMESLOT_ALLOCATION = 1;
		m->Exist_DOWNLINK_TFI_ASSIGNMENT = 1;
		m->DOWNLINK_TFI_ASSIGNMENT = DL_TFI;
		m->Packet_Timing_Advance = with_index(index);
		(void)pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_DOWNLINK_ASSIGNMENT);
	} else {
		Packet_Uplink_Assignment_t *m = &msg.u.Packet_Uplink_Assignment;
		PUA_GPRS_t *g = &m->u.PUA_GPRS_Struct;

		m->ID.UnionType = 1;
		m->ID.u.TLLI = OUR_TLLI;
		g->Packet_Timing_Advance = with_index(index);
		g->UnionType = 1;
		g->u.Dynamic_Allocation.Exist_UPLINK_TFI_ASSIGNMENT = 1;
		g->u.Dynamic_Allocation.UPLINK_TFI_ASSIGNMENT = UL_TFI;
		g->u.Dynamic_Allocation.u.Timeslot_Allocation[TS].Exist = 1;
		g->u.Dynamic_Allocation.u.Timeslot_Allocation[TS].USF_TN = 2;
		(void)pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ASSIGNMENT);
	}
	assert(index_used == NO_TA || index_used == 0xff || index_tn == TS);
	return index_used;
}

static int acked_index(bool present, int index) {
	RlcMacDownlink_t msg = {0};
	Common_Uplink_Ack_Nack_Data_t *c =
	        &msg.u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct.Common_Uplink_Ack_Nack_Data;

	msg.u.Packet_Uplink_Ack_Nack.UPLINK_TFI = UL_TFI;
	c->Exist_Packet_Timing_Advance = present;
	c->Packet_Timing_Advance = with_index(index);
	(void)pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ACK_NACK);
	return index_used;
}

static int global_index(bool downlink, uint8_t tfi, int ul, int dl) {
	RlcMacDownlink_t msg = {0};
	Packet_Power_Control_Timing_Advance_t *m = &msg.u.Packet_Power_Control_Timing_Advance;
	Global_Packet_Timing_Advance_t *g = &m->u.GlobalTimingOrPower.u.Global_Packet_Timing_Advance;

	m->ID.u.Global_TFI.UnionType = downlink;
	m->ID.u.Global_TFI.u.UPLINK_TFI = tfi;
	m->UnionType = 1;
	g->Exist_UPLINK_TIMING_ADVANCE = ul != NO_TA;
	g->UPLINK_TIMING_ADVANCE_INDEX = (uint8_t)ul;
	g->UPLINK_TIMING_ADVANCE_TIMESLOT_NUMBER = TS;
	g->Exist_DOWNLINK_TIMING_ADVANCE = dl != NO_TA;
	g->DOWNLINK_TIMING_ADVANCE_INDEX = (uint8_t)dl;
	g->DOWNLINK_TIMING_ADVANCE_TIMESLOT_NUMBER = TS;
	(void)pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_POWER_CONTROL_TIMING_ADVANCE);
	return index_used;
}

/* IMMEDIATE ASSIGNMENTs of the emulator's cell (rlcmac_dl_ass_access.c); octet 10 is the TA. */
static void downlink(bool valid) {
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x30, 0x0f, 0x02, 0x00, 0x7d, 0x9a, 0x88, 17, 0x00,
	                  0xd7, 0x82, 0xf1, 0x98, 0x89, 0x40, 0x23, 0x2b, 0x2b, 0x2b, 0x2b};

	if (!valid)
		ia[18] ^= 0x20; /* TA_VALID */
	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(0, ia));
	assert(established == (valid ? 17 : 0xff));
	assert(index_used == 0xff);

	assert(power_control(true, DL_TFI, true, 20) == 20);
	assert(power_control(true, DL_TFI, false, 0) == 0);
	assert(power_control(true, DL_TFI, true, NO_TA) == NO_TA);
	assert(power_control(true, DL_TFI + 1, true, 21) == NO_TA);
	assert(power_control(false, DL_TFI, true, 21) == NO_TA);
	assert(power_only() == NO_TA);
	assert(downlink_assignment(OUR_TLLI, 63) == 63);
	assert(downlink_assignment(OUR_TLLI, NO_TA) == NO_TA);
	assert(downlink_assignment(OUR_TLLI ^ 1, 22) == NO_TA);

	/* The uplink's index doesn't count without an uplink TBF. */
	assert(assigned_index(true, 15) == 15 && assigned_index(true, NO_TA) == 0xff);
	assert(global_index(true, DL_TFI, 4, 0) == 0 && global_index(true, DL_TFI, 4, NO_TA) == 0xff);
	assert(global_index(true, DL_TFI + 1, 4, 5) == NO_TA);
	assert(power_only() == NO_TA && index_used == NO_TA);
}

static void uplink(void) {
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x10, 0x0f, 0x02, 0x00, 0x78, 0x25, 0xa0, 33, 0x00,
	                  0xc0, 0x09, 0x10, 0xab, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b};

	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(6381, ia));
	assert(established == 33 && index_used == 0xff);
	lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(TS, 6391, 7));
	assert(uplink_assignment(OUR_TLLI ^ 1, 40) == NO_TA);
	assert(uplink_assignment(OUR_TLLI, 41) == 41);
	assert(uplink_ack(UL_TFI, 42) == 42);
	assert(uplink_ack(UL_TFI, NO_TA) == NO_TA);
	assert(uplink_ack(UL_TFI + 1, 43) == NO_TA);
	assert(power_control(false, UL_TFI, false, 44) == 44);

	assert(assigned_index(false, 3) == 3);
	assert(acked_index(false, NO_TA) == NO_TA && acked_index(true, 6) == 6);
	assert(global_index(false, UL_TFI, 7, NO_TA) == 7);
	/* A downlink TBF besides: its index first, the uplink's when it has none. */
	assert(assigned_index(true, NO_TA) == 7 && assigned_index(true, 12) == 12);
	assert(acked_index(true, 8) == 12 && assigned_index(false, NO_TA) == 12);
	assert(global_index(false, UL_TFI, 9, NO_TA) == 9);
	assert(acked_index(true, NO_TA) == 0xff);
}

int main(int argc, char **argv) {
	static const struct log_info_cat cats[] = {
	        {.name = "DRLCMAC", .enabled = 1, .loglevel = LOGL_NOTICE}};
	static const struct log_info logs = {.cat = cats, .num_cat = 1};
	static uint8_t llc[] = {0x01, 0xc0, 0x00, 0x08, 0x01, 0x01, 0xd5, 0x71, 0x00, 0x00};
	struct osmo_gprs_rlcmac_prim *prim;

	assert(argc == 2);
	osmo_init_logging2(talloc_named_const(NULL, 1, "packet_ta"), &logs);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_RLCMAC, 0);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_TBFUL, 0);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_TBFDL, 0);
	assert(osmo_gprs_rlcmac_init(OSMO_GPRS_RLCMAC_LOCATION_MS) == 0);
	osmo_gprs_rlcmac_prim_set_up_cb(up_cb, NULL);
	osmo_gprs_rlcmac_prim_set_down_cb(down_cb, NULL);
	prim = osmo_gprs_rlcmac_prim_alloc_gmmrr_assign_req(0xffffffffu, OUR_TLLI);
	assert(osmo_gprs_rlcmac_prim_upper_down(prim) == 0);
	prim = osmo_gprs_rlcmac_prim_alloc_grr_unitdata_req(OUR_TLLI, llc, sizeof(llc));
	prim->grr.unitdata_req.sapi = OSMO_GPRS_RLCMAC_LLC_SAPI_SNDCP3;
	prim->grr.unitdata_req.radio_prio = 1;
	assert(osmo_gprs_rlcmac_prim_upper_down(prim) == 0);

	if (!strcmp(argv[1], "uplink"))
		uplink();
	else
		downlink(!strcmp(argv[1], "valid"));
	return 0;
}
