/* SPDX-License-Identifier: MIT */
/*
 * What RLC/MAC still sends after the messages and timers that end or move a TBF: the phone may use a
 * block, a carrier or a timing advance index only while they are its own. Every message comes as it is
 * coded on the air. Layer 1's side of a change is in test_l1_bridge.c and test_l1_pdch_switch.c.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/timer_compat.h>
#include <osmocom/gprs/rlcmac/csn1_defs.h>
#include <osmocom/gprs/rlcmac/gre.h>
#include <osmocom/gprs/rlcmac/rlc_window_dl.h>
#include <osmocom/gprs/rlcmac/rlc_window_ul.h>
#include <osmocom/gprs/rlcmac/rlcmac.h>
#include <osmocom/gprs/rlcmac/rlcmac_dec.h>
#include <osmocom/gprs/rlcmac/rlcmac_prim.h>
#include <osmocom/gprs/rlcmac/rlcmac_private.h>
#include <osmocom/gprs/rlcmac/tbf_dl.h>
#include <osmocom/gprs/rlcmac/tbf_ul.h>
#include <osmocom/gprs/rlcmac/types.h>

#define OUR_TLLI 0x782f1988u
#define TS       7u
#define UL_TFI   9u
#define UL_USF   2u
#define DL_TFI   5u
#define CCCH     6381u
#define DATA     6448u /* 13 x 496: a block's first frame */
#define NONE     0xffu

static enum { NOT_READY, IDLE, ACCESS, TRANSFER } grr = IDLE;
static unsigned requests, releases;
static double now, grr_until;

/* The last block, and its kind: an uplink control message type, or one of these. */
#define NOTHING (-1)
#define A_DATA  100
#define A_BURST 101 /* a PACKET CONTROL ACKNOWLEDGEMENT in access bursts */
static uint8_t block[64], block_len;

/* What layer 1 has been told. */
static uint8_t ta_index, ta_index_tn;
static struct {
	unsigned n;
	uint8_t mask, usf;
	uint32_t start;
} ul_cfg, dl_cfg;

/* The frame from which the orders hold, and an index that waits for it. */
static uint32_t param_start = UINT32_MAX;
static struct {
	bool waits;
	uint8_t index, tn;
	uint32_t start;
} later;
static uint8_t advance = NONE;
static uint32_t advance_start;

void osmo_l23_packet_param_start(uint32_t start_fn) { param_start = start_fn; }

void osmo_l23_packet_ta(uint8_t ta) {
	advance = ta;
	advance_start = param_start;
}

void osmo_l23_packet_ta_index(uint8_t index, uint8_t tn, bool wide) {
	if (param_start != UINT32_MAX) {
		later.waits = true;
		later.index = index;
		later.tn = tn;
		later.start = param_start;
		return;
	}
	ta_index = index;
	ta_index_tn = tn;
}

static void frame(uint32_t fn) {
	if (!later.waits || fn < later.start)
		return;
	ta_index = later.index;
	ta_index_tn = later.tn;
	later.waits = false;
}

/* The assignments' channels, as port/inproc/l23_gprs.c gets them, and what it says to them. */
static struct {
	unsigned n;
	uint32_t start;
	uint8_t slots;
	bool moves, carriers;
} asked;
static int carriers_answer;

int osmo_l23_packet_assignment(uint32_t start_fn, uint8_t slots, bool moves, const Frequency_Parameters_t *freq) {
	asked.n++;
	asked.start = start_fn;
	asked.slots = slots;
	asked.moves = moves;
	asked.carriers = freq && freq->UnionType == 0 && freq->u.ARFCN == 77 && freq->TSC == 3;
	return carriers_answer;
}

static struct gprs_rlcmac_entity *gre(void) {
	return llist_first_entry(&g_rlcmac_ctx->gre_list, struct gprs_rlcmac_entity, entry);
}

static int up(struct osmo_gprs_rlcmac_prim *p, void *data) { return 0; }

/* The states are the packet radio resource FSM's; test_grr.c checks the real one. */
static int down(struct osmo_gprs_rlcmac_prim *p, void *data) {
	switch (p->oph.primitive) {
	case OSMO_GPRS_RLCMAC_L1CTL_RACH:
		if (grr != IDLE)
			return -1;
		grr = ACCESS;
		grr_until = now + 0.9;
		requests++;
		return 0;
	case OSMO_GPRS_RLCMAC_L1CTL_PDCH_ESTABLISH:
		if (grr != IDLE && grr != ACCESS)
			return -1;
		grr = TRANSFER;
		return 0;
	case OSMO_GPRS_RLCMAC_L1CTL_PDCH_RELEASE:
		if (grr != TRANSFER)
			return -1;
		grr = NOT_READY;
		grr_until = now + 0.2;
		ta_index = NONE;
		releases++;
		return 0;
	case OSMO_GPRS_RLCMAC_L1CTL_PDCH_DATA:
		if (grr != TRANSFER)
			return -1;
		block_len = p->l1ctl.pdch_data_req.data_len;
		memcpy(block, p->l1ctl.pdch_data_req.data, block_len);
		return 0;
	case OSMO_GPRS_RLCMAC_L1CTL_CFG_UL_TBF:
		if (grr != TRANSFER)
			return -1;
		ul_cfg.n++;
		ul_cfg.mask = p->l1ctl.cfg_ul_tbf_req.ul_slotmask;
		ul_cfg.start = p->l1ctl.cfg_ul_tbf_req.start_fn;
		ul_cfg.usf = NONE;
		for (unsigned i = 0; i < 8; i++)
			if (ul_cfg.mask & 1u << i)
				ul_cfg.usf = p->l1ctl.cfg_ul_tbf_req.ul_usf[i];
		return 0;
	case OSMO_GPRS_RLCMAC_L1CTL_CFG_DL_TBF:
		if (grr != TRANSFER)
			return -1;
		dl_cfg.n++;
		dl_cfg.mask = p->l1ctl.cfg_dl_tbf_req.dl_slotmask;
		dl_cfg.start = p->l1ctl.cfg_dl_tbf_req.start_fn;
		return 0;
	default:
		return grr == TRANSFER ? 0 : -1;
	}
}

static void run(double seconds) {
	const double end = now + seconds;
	struct timespec *mono = osmo_clock_override_gettimespec(CLOCK_MONOTONIC);

	while (now < end) {
		now += 0.005;
		osmo_gettimeofday_override_time = (struct timeval){1000 + (long)now, (long)((now - (long)now) * 1e6)};
		*mono = (struct timespec){1000 + (long)now, (long)((now - (long)now) * 1e9)};
		osmo_timers_prepare();
		osmo_timers_update();
		if (grr == ACCESS && now >= grr_until) {
			grr = NOT_READY;
			grr_until = now + 0.2;
		} else if (grr == NOT_READY && now >= grr_until) {
			grr = IDLE;
			osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_ready_ind());
		}
	}
}

/* What goes out in the uplink block at fn, when the last block received named this USF. */
static int rts_on(uint8_t tn, uint32_t fn, uint8_t usf) {
	block_len = 0;
	frame(fn - 9);
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(tn, fn, usf));
	frame(fn);
	if (!block_len)
		return NOTHING;
	if (block_len < 23)
		return A_BURST;
	return block[0] >> 6 == 0 ? A_DATA : block[1] >> 2;
}

static int rts(uint32_t fn, uint8_t usf) { return rts_on(TS, fn, usf); }

static uint32_t next_block(uint32_t fn) {
	do
		fn++;
	while (fn % 13 != 0 && fn % 13 != 4 && fn % 13 != 8);
	return fn;
}

/* Nothing goes out in any of these blocks, whoever they are given to. */
static void silent_on(uint8_t tn, uint32_t fn, unsigned blocks) {
	for (; blocks; blocks--, fn = next_block(fn))
		for (uint8_t usf = 0; usf < 8; usf++)
			assert(rts_on(tn, fn, usf) == NOTHING);
}

static void silent(uint32_t fn, unsigned blocks) { silent_on(TS, fn, blocks); }

static void send_len(uint8_t mark, size_t len) {
	uint8_t llc[1500] = {0x01, 0xc0, mark};
	struct osmo_gprs_rlcmac_prim *p;

	memset(llc + 3, mark, sizeof(llc) - 3);
	p = osmo_gprs_rlcmac_prim_alloc_grr_unitdata_req(OUR_TLLI, llc, len);
	p->grr.unitdata_req.sapi = OSMO_GPRS_RLCMAC_LLC_SAPI_SNDCP3;
	p->grr.unitdata_req.radio_prio = 1;
	assert(osmo_gprs_rlcmac_prim_upper_down(p) == 0);
}

static void send(uint8_t mark) { send_len(mark, 10); }

static uint8_t *out;
static unsigned bit;

static void put(uint32_t value, unsigned bits) {
	while (bits--) {
		out[bit / 8] = (uint8_t)((out[bit / 8] & ~(0x80u >> bit % 8)) |
		                         ((value >> bits & 1) ? 0x80u >> bit % 8 : 0));
		bit++;
	}
}

/* An IMMEDIATE ASSIGNMENT's rest octets start at octet 12, their padding is 0x2b. */
static void assign_uplink(uint8_t index) {
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x10, 0x0f, 0x02, 0x00, 0x78, 0x25, 0xa0, 33, 0x00};

	memset(ia + 12, 0x2b, sizeof(ia) - 12);
	out = ia;
	bit = 96;
	put(3, 2); /* HH */
	put(0, 2); /* a packet uplink assignment */
	put(1, 1); /* with a TFI */
	put(UL_TFI, 5);
	put(0, 2); /* no polling, dynamic allocation */
	put(UL_USF, 3);
	put(0, 1); /* USF_GRANULARITY */
	put(0, 1); /* no P0 */
	put(0, 2); /* CS-1 */
	put(0, 1); /* TLLI_BLOCK_CHANNEL_CODING */
	put(0, 1); /* no alpha */
	put(0, 5); /* gamma */
	put(index != NONE, 1);
	if (index != NONE)
		put(index, 4);
	put(0, 1); /* no starting time */
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(CCCH, ia));
	assert(grr == TRANSFER && gre()->ul_tbf && gre()->ul_tbf->cur_alloc.ul_tfi == UL_TFI);
}

/* A block at fn, which layer 1 has four frames later. */
static void receive(uint8_t tn, uint32_t fn, uint8_t data[23]) {
	frame(fn + 4);
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(tn, fn, 0, 0, 0, data, 23));
	frame(fn + 4);
}

static void pacch_on(uint8_t tn, RlcMacDownlink_t *msg, uint8_t type, uint32_t fn) {
	uint8_t data[23];
	struct bitvec v = {.data = data, .data_len = sizeof(data)};

	memset(data, 0x2b, sizeof(data));
	msg->PAYLOAD_TYPE = 1;
	msg->USF = 7;
	msg->u.MESSAGE_TYPE = type;
	assert(osmo_gprs_rlcmac_encode_downlink(&v, msg) == 0);
	receive(tn, fn, data);
}

static void pacch(RlcMacDownlink_t *msg, uint8_t type, uint32_t fn) { pacch_on(TS, msg, type, fn); }

static RlcMacDownlink_t *uplink_ack(uint8_t ssn, bool final) {
	static RlcMacDownlink_t msg;
	Packet_Uplink_Ack_Nack_t *ack = &msg.u.Packet_Uplink_Ack_Nack;
	Ack_Nack_Description_t *d = &ack->u.PU_AckNack_GPRS_Struct.Ack_Nack_Description;

	memset(&msg, 0, sizeof(msg));
	ack->UPLINK_TFI = UL_TFI;
	d->FINAL_ACK_INDICATION = final;
	d->STARTING_SEQUENCE_NUMBER = ssn;
	memset(d->RECEIVED_BLOCK_BITMAP, 0xff, sizeof(d->RECEIVED_BLOCK_BITMAP));
	return &msg;
}

#define ACK_NACK OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ACK_NACK

static void assign_downlink_pacch(uint32_t fn, uint8_t index) {
	RlcMacDownlink_t msg = {0};
	Packet_Downlink_Assignment_t *a = &msg.u.Packet_Downlink_Assignment;

	a->ID.UnionType = 1;
	a->ID.u.TLLI = OUR_TLLI;
	a->TIMESLOT_ALLOCATION = 0x80 >> TS;
	a->Exist_DOWNLINK_TFI_ASSIGNMENT = 1;
	a->DOWNLINK_TFI_ASSIGNMENT = DL_TFI;
	if (index != NONE) {
		a->Packet_Timing_Advance.Exist_IndexAndtimeSlot = 1;
		a->Packet_Timing_Advance.TIMING_ADVANCE_INDEX = index;
		a->Packet_Timing_Advance.TIMING_ADVANCE_TIMESLOT_NUMBER = TS;
	}
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_DOWNLINK_ASSIGNMENT, fn);
	assert(gre()->dl_tbf);
}

/* A downlink data block, the last one polled for with an RRBP of 13 frames. */
static void downlink_data(uint32_t fn, unsigned bsn, bool last) {
	uint8_t d[23];

	memset(d, 0x2b, sizeof(d));
	d[0] = last ? 0x0f : 0x07;
	d[1] = (uint8_t)(DL_TFI << 1 | last);
	d[2] = (uint8_t)(bsn << 1);
	d[3] = 5 << 2 | 1;
	receive(TS, fn, d);
}

/* One in the middle that asks for an acknowledgement 13 frames later. */
static void downlink_data_polled(uint32_t fn, unsigned bsn) {
	uint8_t d[23];

	memset(d, 0x2b, sizeof(d));
	d[0] = 0x0f;
	d[1] = DL_TFI << 1;
	d[2] = (uint8_t)(bsn << 1);
	d[3] = 5 << 2 | 1;
	receive(TS, fn, d);
}

/* An uplink TBF past its contention resolution, that has more to send than the test needs. */
static uint32_t uplink_runs(uint8_t index) {
	send_len(0x11, 1500);
	assign_uplink(index);
	assert(rts(DATA, UL_USF) == A_DATA);
	pacch(uplink_ack(1, false), ACK_NACK, DATA + 4);
	assert(!gprs_rlcmac_ul_tbf_in_contention_resolution(gre()->ul_tbf));
	assert(rts(DATA + 17, UL_USF) == A_DATA);
	return DATA + 17;
}

static uint32_t both_run(uint8_t ul_index, uint8_t dl_index) {
	uint32_t fn = uplink_runs(ul_index);

	assign_downlink_pacch(fn, dl_index);
	downlink_data(fn + 13, 0, false);
	return fn + 13;
}

/* RAD2-1, TS 45.010 6.5.2: the index is the TBF's. */
static void index_downlink_ends(void) {
	uint32_t fn = both_run(3, 12);

	assert(ta_index == 12 && ta_index_tn == TS);
	downlink_data(fn, 1, true);
	assert(rts(fn + 13, 7) == OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_DOWNLINK_ACK_NACK && ta_index == 12);
	run(0.1); /* T3192, 0 here */
	assert(!gre()->dl_tbf && gre()->ul_tbf && ta_index == 3 && ta_index_tn == TS);
}

static void index_uplink_ends(void) {
	uint32_t fn;

	send(0x11);
	assign_uplink(3);
	assert(ta_index == 3);
	fn = DATA;
	assign_downlink_pacch(fn - 26, NONE);
	assert(ta_index == 3);
	assert(rts(fn, UL_USF) == A_DATA);
	pacch(uplink_ack(1, true), ACK_NACK, fn + 4);
	assert(!gre()->ul_tbf && gre()->dl_tbf && ta_index == NONE);
}

/* A TBF that only waits for its assignment has none, whatever the last one's was. */
static void index_new_uplink(void) {
	RlcMacDownlink_t *ack;

	send(0x11);
	assign_uplink(3);
	assert(rts(DATA, UL_USF) == A_DATA);
	send(0x22);
	ack = uplink_ack(1, true);
	ack->SP = 1;
	ack->u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct.Exist_AdditionsR99 = 1;
	ack->u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct.AdditionsR99.TBF_EST = 1;
	pacch(ack, ACK_NACK, DATA + 13);
	assert(ta_index == 3);
	assert(rts(DATA + 26, 7) == OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_RESOURCE_REQUEST);
	assert(gre()->ul_tbf && ta_index == NONE);
}

/* Both end, 28 ms before the channel does. */
static void index_both_end(void) {
	uint32_t fn;

	send(0x11);
	assign_uplink(3);
	assert(rts(DATA, UL_USF) == A_DATA);
	fn = DATA + 4;
	pacch(uplink_ack(1, true), ACK_NACK, fn);
	assert(!gre()->ul_tbf && !releases && ta_index == NONE);
	silent(fn + 13, 6);
}

/* The downlink TBF's successor keeps the one it was given. */
static void index_downlink_again(void) {
	uint32_t fn = both_run(3, 12);

	assign_downlink_pacch(fn, 7);
	assert(rts(fn + 13, 7) == NOTHING);
	assert(gre()->dl_tbf && ta_index == 7);
	assign_downlink_pacch(fn + 13, NONE);
	assert(rts(fn + 26, 7) == NOTHING);
	assert(ta_index == 3);
}

/* RAD2-3, TS 44.060 8.1.1.4, 8.1.2.8 and 11.2.26: PACKET TBF RELEASE. */
static void tbf_release(uint32_t fn, uint8_t uplink_tfi, bool ul, bool dl, uint8_t cause, int rrbp) {
	RlcMacDownlink_t msg = {.SP = rrbp >= 0, .RRBP = (uint8_t)(rrbp < 0 ? 0 : rrbp)};
	Packet_TBF_Release_t *r = &msg.u.Packet_TBF_Release;

	r->Global_TFI.UnionType = uplink_tfi == NONE;
	if (uplink_tfi == NONE)
		r->Global_TFI.u.DOWNLINK_TFI = DL_TFI;
	else
		r->Global_TFI.u.UPLINK_TFI = uplink_tfi;
	r->UPLINK_RELEASE = ul;
	r->DOWNLINK_RELEASE = dl;
	r->TBF_RELEASE_CAUSE = cause;
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_TBF_RELEASE, fn);
}

#define NORMAL   0
#define ABNORMAL 2

/* An acknowledgement of CTRL_ACK 3, the only block the phone still sends. */
#define CTRL_ACK OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_CONTROL_ACK

/* The frames that waited go out after a new access. */
static void access_again(uint8_t mark, uint32_t fn) {
	run(0.5);
	assert(releases == 1 && requests == 2 && grr == ACCESS);
	assign_uplink(NONE);
	assert(rts(fn, UL_USF) == A_DATA && memchr(block, mark, block_len));
}

static void release_uplink(void) {
	uint32_t fn = uplink_runs(3);

	send(0x22);
	tbf_release(fn, UL_TFI, true, false, ABNORMAL, -1);
	assert(!gre()->ul_tbf && ta_index == NONE && !ul_cfg.mask);
	silent(fn + 13, 20);
	access_again(0x22, DATA + 1300);
}

/* The poll is answered, also the latest there is, before the channel goes. */
static void release_uplink_polled(void) {
	uint32_t fn = uplink_runs(3);

	tbf_release(fn, UL_TFI, true, false, ABNORMAL, 3);
	silent(fn + 13, 2);
	run(17 * 0.0046);
	assert(!releases);
	silent(fn + 22, 1);
	assert(rts(fn + 26, 7) == CTRL_ACK);
	silent(fn + 30, 10);
	run(0.05);
	assert(releases == 1);
}

/* A poll whose block layer 1 never asked for doesn't keep the channel. */
static void release_poll_lost(void) {
	uint32_t fn = uplink_runs(3);

	tbf_release(fn, UL_TFI, true, false, ABNORMAL, 0);
	run(0.3);
	assert(releases == 1);
}

static void release_uplink_of_both(void) {
	uint32_t fn = both_run(3, 12);

	downlink_data(fn, 1, true); /* polled for */
	tbf_release(fn, UL_TFI, true, false, ABNORMAL, -1);
	assert(!gre()->ul_tbf && !gre()->dl_tbf && ta_index == NONE);
	silent(fn + 13, 20);
	run(0.1);
	assert(releases == 1);
}

static void release_downlink(void) {
	uint32_t fn = both_run(3, 12);

	downlink_data(fn, 1, true);
	tbf_release(fn, NONE, false, true, ABNORMAL, 1);
	assert(!gre()->dl_tbf && gre()->ul_tbf && ta_index == 3);
	assert(rts(fn + 13, 7) == NOTHING); /* the acknowledgement of the TBF that is gone */
	assert(rts(fn + 17 + (fn % 13 == 8 || fn % 13 == 9), 7) == CTRL_ACK);
	assert(rts(fn + 26, UL_USF) == A_DATA);
	run(0.3);
	assert(!releases);
}

static void release_downlink_alone(void) {
	uint32_t fn = both_run(3, 12);

	tbf_release(fn, NONE, true, true, NORMAL, -1);
	assert(!gre()->dl_tbf && !gre()->ul_tbf && ta_index == NONE);
	silent(fn + 13, 20);
}

/* Normally, the LLC frame that is being sent goes out to its end, and nothing after it. */
static void release_uplink_normal(void) {
	uint32_t fn = uplink_runs(NONE);
	unsigned blocks = 0, cv = 15, bsn = 2;

	send(0x22);
	tbf_release(fn, UL_TFI, true, false, NORMAL, -1);
	assert(gre()->ul_tbf);
	for (fn += 13; cv; fn += 13) {
		assert(rts(fn, UL_USF) == A_DATA && !memchr(block, 0x22, block_len));
		cv = block[0] >> 2 & 15;
		assert(++blocks < 100);
		if (++bsn % 32 == 0)
			pacch(uplink_ack(bsn & 127, false), ACK_NACK, fn + 4);
	}
	assert(blocks > 60);
	pacch(uplink_ack(bsn & 127, true), ACK_NACK, fn);
	assert(!gre()->ul_tbf);
	access_again(0x22, fn + 1300);
}

/* Before its first block there is no frame to end. */
static void release_uplink_at_once(void) {
	send(0x11);
	assign_uplink(NONE);
	tbf_release(DATA - 13, UL_TFI, true, false, NORMAL, -1);
	silent(DATA, 20);
	access_again(0x11, DATA + 1300);
}

/* Another phone's, one for a direction there is none in, and one for neither. */
static void release_others(void) {
	uint32_t fn = uplink_runs(3);

	tbf_release(fn, UL_TFI + 1, true, true, ABNORMAL, 0);
	tbf_release(fn, NONE, true, true, ABNORMAL, 0);
	tbf_release(fn, UL_TFI, false, true, ABNORMAL, 0);
	tbf_release(fn, UL_TFI, false, false, ABNORMAL, 0);
	assert(rts(fn + 13, 7) == NOTHING && rts(fn + 17, UL_USF) == A_DATA && ta_index == 3);
}

/* RAD2-6, 8.3 and 11.2.15: PACKET PDCH RELEASE names the timeslots that stay. */
static void pdch_release(uint32_t fn, uint8_t slots_left) {
	RlcMacDownlink_t msg = {0};

	msg.u.Packet_PDCH_Release.TIMESLOTS_AVAILABLE = slots_left;
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_PDCH_RELEASE, fn);
}

static void slot_released(void) {
	uint32_t fn = both_run(3, 12);

	send(0x22);
	downlink_data(fn, 1, true);
	pdch_release(fn, (uint8_t)~(0x80 >> TS));
	assert(!gre()->ul_tbf && !gre()->dl_tbf && releases == 1 && ta_index == NONE);
	silent(fn + 13, 20);
	access_again(0x22, DATA + 1300);
}

static void slot_kept(void) {
	uint32_t fn = both_run(3, 12);

	downlink_data(fn, 1, true);
	pdch_release(fn, 0x80 >> TS);
	assert(rts(fn + 13, 7) == OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_DOWNLINK_ACK_NACK);
	assert(rts(fn + 17, UL_USF) == A_DATA && !releases && ta_index == 12);
}

/* RAD2-5, TS 44.060 table 13.1: T3182 (5 s) runs too while the window is full. A block a multiframe
 * goes out, as long as the USF names the phone. */
static uint32_t blocks_for(uint32_t fn, double seconds) {
	for (const double end = now + seconds; now < end; fn += 13) {
		if (gre()->ul_tbf && !releases)
			assert(rts(fn, UL_USF) == A_DATA);
		else
			silent(fn, 1);
		run(0.06);
	}
	return fn;
}

/* 64 blocks unacknowledged: the next one is the first of them again. */
static uint32_t fill_window(uint32_t fn) {
	unsigned v_a = gre()->ul_tbf->ulw->v_a;

	while ((gre()->ul_tbf->ulw->v_s - v_a) % 128 != 64) {
		assert(rts(fn, UL_USF) == A_DATA);
		fn += 13;
	}
	return fn;
}

static void window_lost(void) {
	uint32_t fn;

	send_len(0x11, 1500);
	fn = uplink_runs(3) + 13;
	fn = blocks_for(fill_window(fn), 4.8);
	assert(gre()->ul_tbf);
	fn = blocks_for(fn, 0.3);
	assert(!gre()->ul_tbf && ta_index == NONE);
	silent(fn, 20);
	access_again(0x11, fn + 1300);
}

static void window_acknowledged(void) {
	uint32_t fn;

	send_len(0x11, 1500);
	fn = fill_window(uplink_runs(3) + 13);
	fn = blocks_for(fn, 4);
	pacch(uplink_ack(20, false), ACK_NACK, fn);
	/* Room for some more, and then it is full again: 5 s from there. */
	fn = blocks_for(fn + 13, 4.5);
	assert(gre()->ul_tbf);
	fn = blocks_for(fn, 2);
	assert(!gre()->ul_tbf);
}

/* TS 44.060 8.7.2: the downlink TBF goes with it. */
static void window_lost_both(void) {
	uint32_t fn;

	send_len(0x11, 1500);
	fn = fill_window(both_run(3, 12) + 13);
	for (unsigned i = 0; i < 4; i++) {
		fn = blocks_for(fn, 1.2);
		downlink_data(fn - 13, 1, false);
	}
	assert(gre()->ul_tbf && gre()->dl_tbf);
	fn = blocks_for(fn, 0.3);
	assert(!gre()->dl_tbf && releases == 1);
	silent(fn, 20);
}

/* RAD2-5, TS 44.060 9.3.3.2: N3102. Each TBF is acknowledged once, which resolves the contention and adds
 * PAN_INC, and then T3182 takes PAN_DEC. The cell's options: PAN_MAX 4. */
static unsigned cells_lost;
void osmo_l23_rlcmac_new_cell(void) __attribute__((weak));
void osmo_l23_packet_cell_lost(void);
void osmo_l23_packet_cell_lost(void) {
	assert(!gre()->ul_tbf && !gre()->dl_tbf);
	cells_lost++;
}

static void cell_options(uint8_t dec, uint8_t inc) {
	GPRS_Cell_Options_t *o = &g_rlcmac_ctx->si13ro.u.PBCCH_Not_present.GPRS_Cell_Options;

	g_rlcmac_ctx->si13_available = true;
	o->Exist_PAN = dec || inc;
	o->PAN_DEC = dec;
	o->PAN_INC = inc;
	o->PAN_MAX = 0;
}

/* Returns after so many TBFs lost one after the other; the first runs from fn on. */
static uint32_t lose_uplinks(uint32_t fn, unsigned count) {
	for (;;) {
		fn = blocks_for(fill_window(fn), 5.2);
		assert(!gre()->ul_tbf);
		if (!--count)
			return fn;
		send_len(0x11, 1500);
		run(0.5);
		releases = 0;
		assign_uplink(NONE);
		fn += 1300;
		assert(rts(fn, UL_USF) == A_DATA);
		pacch(uplink_ack(1, false), ACK_NACK, fn + 4);
		fn += 13;
	}
}

static void n3102_cell_lost(void) {
	cell_options(3, 1);
	lose_uplinks(uplink_runs(3) + 13, 1);
	assert(!cells_lost);
	releases = 0;
	send_len(0x11, 1500);
	run(0.5);
	assign_uplink(NONE);
	assert(rts(DATA + 13000, UL_USF) == A_DATA);
	pacch(uplink_ack(1, false), ACK_NACK, DATA + 13004);
	/* An acknowledgement that acknowledges nothing new adds nothing. */
	for (unsigned i = 0; i < 4; i++)
		pacch(uplink_ack(1, false), ACK_NACK, DATA + 13017 + 13 * i);
	lose_uplinks(DATA + 13078, 1);
	assert(cells_lost == 1);
}

static void n3102_recovers(void) {
	cell_options(3, 3);
	lose_uplinks(uplink_runs(3) + 13, 5);
	assert(!cells_lost);
}

static void n3102_new_cell(void) {
	cell_options(3, 1);
	lose_uplinks(uplink_runs(3) + 13, 1);
	osmo_l23_rlcmac_new_cell();
	releases = 0;
	send_len(0x11, 1500);
	run(0.5);
	assign_uplink(NONE);
	assert(rts(DATA + 13000, UL_USF) == A_DATA);
	pacch(uplink_ack(1, false), ACK_NACK, DATA + 13004);
	lose_uplinks(DATA + 13013, 1);
	assert(!cells_lost);
}

static void n3102_off(void) {
	cell_options(7, 0);
	lose_uplinks(uplink_runs(3) + 13, 3);
	assert(!cells_lost);
}

static void n3102_not_sent(void) {
	cell_options(0, 0);
	lose_uplinks(uplink_runs(3) + 13, 3);
	assert(!cells_lost);
}

/* RAD2-7, TS 44.060 7.1.3.2.2, 8.1.1.1.3a and 11.2.1: PACKET ACCESS REJECT. The entry before ours is
 * another phone's. wait: in s, or with fine in units of 20 ms; negative: none. */
static void reject(uint32_t fn, RejectID_t id, int wait, bool fine) {
	RlcMacDownlink_t msg = {0};
	Packet_Access_Reject_t *r = &msg.u.Packet_Access_Reject;

	r->Count_Reject = 2;
	r->Reject[0] = (Reject_t){.ID = {.u.TLLI = OUR_TLLI ^ 1}, .Exist_Wait = 1, .WAIT_INDICATION = 200};
	r->Reject[1].ID = id;
	if (wait >= 0) {
		r->Reject[1].Exist_Wait = 1;
		r->Reject[1].WAIT_INDICATION = (uint8_t)wait;
		r->Reject[1].WAIT_INDICATION_SIZE = fine;
	}
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_ACCESS_REJECT, fn);
}

#define BY_TLLI        ((RejectID_t){.UnionType = 0, .u.TLLI = OUR_TLLI})
#define BY_DL_TFI(tfi) ((RejectID_t){.UnionType = 2, .u.Global_TFI = {.UnionType = 1, .u.DOWNLINK_TFI = (tfi)}})
#define BY_UL_TFI(tfi) ((RejectID_t){.UnionType = 2, .u.Global_TFI = {.UnionType = 0, .u.UPLINK_TFI = (tfi)}})
#define BY_REQUEST     ((RejectID_t){.UnionType = 1})

/* A PACKET RESOURCE REQUEST, in the poll of the last TBF's final acknowledgement. */
static uint32_t request_uplink(void) {
	RlcMacDownlink_t *ack;

	send(0x11);
	assign_uplink(NONE);
	assert(rts(DATA, UL_USF) == A_DATA);
	send(0x22);
	ack = uplink_ack(1, true);
	ack->SP = 1;
	ack->u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct.Exist_AdditionsR99 = 1;
	ack->u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct.AdditionsR99.TBF_EST = 1;
	pacch(ack, ACK_NACK, DATA + 13);
	assert(rts(DATA + 26, 7) == OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_RESOURCE_REQUEST);
	return DATA + 39;
}

static void reject_request(void) {
	uint32_t fn = request_uplink();

	reject(fn, BY_TLLI, 3, false);
	assert(!gre()->ul_tbf);
	silent(fn + 13, 20);
	run(2.9);
	send(0x33);
	assert(releases == 1 && requests == 1);
	run(0.2);
	assert(requests == 2);
	assign_uplink(NONE);
	assert(rts(DATA + 1300, UL_USF) == A_DATA);
}

static void reject_without_wait(void) {
	uint32_t fn = request_uplink();

	reject(fn, BY_TLLI, -1, false);
	silent(fn + 13, 20);
	access_again(0x22, DATA + 1300);
}

static void reject_new_cell(void) {
	reject(request_uplink(), BY_TLLI, 255, false);
	run(1);
	assert(requests == 1);
	osmo_l23_rlcmac_new_cell();
	send(0x33);
	assert(requests == 2);
}

/* The request in a PACKET DOWNLINK ACK/NACK: the downlink TBF goes on, and asks again after the wait. */
static void reject_in_downlink(void) {
	uint32_t fn = DATA;

	send(0x11);
	assign_uplink(NONE);
	assign_downlink_pacch(fn - 26, NONE);
	assert(rts(fn, UL_USF) == A_DATA);
	pacch(uplink_ack(1, true), ACK_NACK, fn + 4);
	assert(!gre()->ul_tbf);
	send(0x22);
	fn += 26;
	for (unsigned i = 0; i < 3; i++) {
		downlink_data_polled(fn + 13, i);
		assert(rts(fn + 26, 7) == OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_DOWNLINK_ACK_NACK);
		assert((gre()->ul_tbf != NULL) == (i != 1));
		if (i == 0)
			reject(fn + 39, BY_DL_TFI(DL_TFI), 60, true);
		assert(gre()->dl_tbf);
		assert(i == 2 || !gre()->ul_tbf);
		silent(fn + 52, 3);
		run(i == 0 ? 1.1 : 0.2);
		fn += 130;
	}
	assert(!releases);
}

/* Another phone's, a PRACH request's, one that isn't one, and one without a request. */
static void reject_others(void) {
	uint8_t garbage[23];
	uint32_t fn = request_uplink();

	reject(fn, (RejectID_t){.u.TLLI = OUR_TLLI ^ 2}, 5, false);
	reject(fn, BY_REQUEST, 5, false);
	reject(fn, BY_DL_TFI(DL_TFI), 5, false);
	reject(fn, BY_UL_TFI(UL_TFI), 5, false);
	memset(garbage, 0xff, sizeof(garbage));
	garbage[0] = 0x47;
	garbage[1] = OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_ACCESS_REJECT << 2;
	receive(TS, fn, garbage);
	assert(gre()->ul_tbf);
	reject(fn, BY_TLLI, 0, false);
	assert(!gre()->ul_tbf);
	access_again(0x22, DATA + 1300);
	reject(DATA + 1300, BY_TLLI, 5, false);
	reject(DATA + 1300, BY_UL_TFI(UL_TFI), 5, false);
	assert(gre()->ul_tbf);
	send(0x33);
	pacch(uplink_ack(1, true), ACK_NACK, DATA + 1304);
	run(0.5);
	assert(requests == 3);
}

/* RAD2-2, RAD2-4, TS 44.060 8.1.1.1.2, 8.1.2.1, 11.2.7 and 11.2.29: assignments during a transfer. */
#define NEW_TS  4u
#define NEW_TFI 12u
#define NEW_USF 5u

/* The start as the message has it: absolute (k < 0, TS 44.018 10.5.2.38) or k blocks after the message. */
static Starting_Frame_Number_t at(uint32_t fn) {
	Starting_Frame_Number_t s = {.UnionType = 0};

	s.u.StartingTime.N32 = fn / 1326 % 32;
	s.u.StartingTime.N51 = fn % 51;
	s.u.StartingTime.N26 = fn % 26;
	return s;
}

#define CARRIER ((Frequency_Parameters_t){.TSC = 3, .UnionType = 0, .u.ARFCN = 77})

static struct ulass {
	RlcMacDownlink_t msg;
	PUA_GPRS_t *g;
	Dynamic_Allocation_t *da;
} ul;

/* For our TFI: another USF and TFI on this timeslot, CS-2. */
static void uplink_assignment(uint8_t tn) {
	memset(&ul, 0, sizeof(ul));
	ul.msg.u.Packet_Uplink_Assignment.ID.u.Global_TFI.u.UPLINK_TFI = UL_TFI;
	ul.g = &ul.msg.u.Packet_Uplink_Assignment.u.PUA_GPRS_Struct;
	ul.g->CHANNEL_CODING_COMMAND = 1;
	ul.g->UnionType = 1;
	ul.da = &ul.g->u.Dynamic_Allocation;
	ul.da->Exist_UPLINK_TFI_ASSIGNMENT = 1;
	ul.da->UPLINK_TFI_ASSIGNMENT = NEW_TFI;
	ul.da->u.Timeslot_Allocation[tn].Exist = 1;
	ul.da->u.Timeslot_Allocation[tn].USF_TN = NEW_USF;
}

static void uplink_index(uint8_t index) {
	ul.g->Packet_Timing_Advance = (Packet_Timing_Advance_t){.Exist_TIMING_ADVANCE_VALUE = 1,
	                                                         .TIMING_ADVANCE_VALUE = 21,
	                                                         .Exist_IndexAndtimeSlot = 1,
	                                                         .TIMING_ADVANCE_INDEX = index,
	                                                         .TIMING_ADVANCE_TIMESLOT_NUMBER = TS};
}

static void send_uplink_assignment(uint32_t fn, int rrbp) {
	ul.msg.SP = rrbp >= 0;
	ul.msg.RRBP = (uint8_t)(rrbp < 0 ? 0 : rrbp);
	pacch(&ul.msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ASSIGNMENT, fn);
}

static uint8_t data_tfi(void) { return block[1] >> 1 & 31; }
static uint8_t data_bsn(void) { return block[2] >> 1; }

/* The uplink block at fn with the old USF, and with the new one. */
static void old_sends(uint32_t fn, uint8_t bsn) {
	assert(rts(fn, NEW_USF) == NOTHING);
	assert(rts(fn, UL_USF) == A_DATA && data_tfi() == UL_TFI && data_bsn() == bsn && block_len == 23);
}

static void new_sends(uint8_t tn, uint32_t fn, uint8_t bsn) {
	assert(rts_on(tn, fn, UL_USF) == NOTHING);
	assert(rts_on(tn, fn, NEW_USF) == A_DATA && data_tfi() == NEW_TFI && data_bsn() == bsn && block_len > 23);
}

/* The poll's answer and one more old block, and then the other timeslot. */
static void uplink_moves(void) {
	uint32_t fn = uplink_runs(3), start = next_block(next_block(fn + 13));

	uplink_assignment(NEW_TS);
	uplink_index(6);
	send_uplink_assignment(fn, 0);
	assert(asked.n == 1 && asked.start == start && asked.slots == 0x80 >> NEW_TS && asked.moves && !asked.carriers);
	assert(ul_cfg.start == start && ul_cfg.mask == 1 << NEW_TS && ul_cfg.usf == NEW_USF);
	assert(advance == 21 && advance_start == start);
	assert(rts(fn + 13, 7) == CTRL_ACK);
	old_sends(next_block(fn + 13), 2);
	assert(ta_index == 3);
	silent(start, 3);
	assert(ta_index == 6);
	new_sends(NEW_TS, next_block(start), 3);
	silent(next_block(start), 5);
	silent_on(NEW_TS - 1, next_block(start), 5);
	run(0.3);
	assert(!releases && requests == 1);
}

/* Not polled for, on the same timeslot: the new USF from the third block on. */
static void uplink_new_usf(void) {
	uint32_t fn = uplink_runs(3);

	uplink_assignment(TS);
	send_uplink_assignment(fn, 1);
	assert(ul_cfg.start == fn + 13 && ul_cfg.usf == NEW_USF && ul_cfg.mask == 1 << TS);
	new_sends(TS, fn + 13, 2);
	assert(rts(fn + 17 + (fn % 13 > 7), 7) == CTRL_ACK);
	assert(ta_index == NONE); /* the assignment has none */
	/* What the network acknowledges under the new TFI */
	pacch(uplink_ack(3, false), ACK_NACK, fn + 26); /* another phone's now */
	assert(gre()->ul_tbf->ulw->v_a == 1);
	RlcMacDownlink_t *ack = uplink_ack(3, false);
	ack->u.Packet_Uplink_Ack_Nack.UPLINK_TFI = NEW_TFI;
	pacch(ack, ACK_NACK, fn + 30);
	assert(gre()->ul_tbf->ulw->v_a == 3);
}

/* 12.21: both codings of the starting time. The old resources until there, and other carriers after it. */
static void uplink_starts_later(void) {
	uint32_t fn = uplink_runs(3), start = fn - fn % 13 + 65;
	uint8_t bsn = 2;

	uplink_assignment(TS);
	uplink_index(6);
	ul.g->Exist_Frequency_Parameters = 1;
	ul.g->Frequency_Parameters = CARRIER;
	ul.da->Exist_TBF_Starting_Time = 1;
	ul.da->TBF_Starting_Time = at(start);
	send_uplink_assignment(fn, -1);
	assert(asked.start == start && asked.moves && asked.carriers && ul_cfg.start == start);
	for (uint32_t b = next_block(fn + 12); b < start; b = next_block(b))
		old_sends(b, bsn++);
	assert(ta_index == 3 && data_tfi() == UL_TFI);
	new_sends(TS, start, bsn++);
	fn = start + 4;
	uplink_assignment(TS);
	ul.msg.u.Packet_Uplink_Assignment.ID.u.Global_TFI.u.UPLINK_TFI = NEW_TFI;
	ul.da->UPLINK_TFI_ASSIGNMENT = UL_TFI;
	ul.da->u.Timeslot_Allocation[TS].USF_TN = UL_USF;
	ul.g->CHANNEL_CODING_COMMAND = 0;
	ul.da->Exist_TBF_Starting_Time = 1;
	ul.da->TBF_Starting_Time = (Starting_Frame_Number_t){.UnionType = 1, .u.k = 9};
	send_uplink_assignment(fn, -1);
	assert(asked.start > fn + 13 && asked.start == ul_cfg.start);
	for (uint32_t b = fn + 13; b < asked.start; b = next_block(b))
		new_sends(TS, b, bsn++);
	old_sends(asked.start, bsn);
}

/* The old carrier's polls for blocks after the change: another phone's there. */
static void uplink_polls_left(void) {
	uint32_t fn = uplink_runs(3), start = fn - fn % 13 + 65;
	RlcMacDownlink_t *ack;

	uplink_assignment(TS);
	ul.g->Exist_Frequency_Parameters = 1;
	ul.g->Frequency_Parameters = CARRIER;
	ul.da->Exist_TBF_Starting_Time = 1;
	ul.da->TBF_Starting_Time = at(start);
	send_uplink_assignment(fn, 0);
	assert(rts(fn + 13, 7) == CTRL_ACK);
	ack = uplink_ack(2, false);
	ack->SP = 1;
	pacch(ack, ACK_NACK, start - 18); /* its poll is the last block before the change */
	assert(rts(start - 5, 7) == CTRL_ACK);
	ack = uplink_ack(2, false);
	ack->SP = 1;
	pacch(ack, ACK_NACK, start - 5);
	assert(rts(start, 7) == NOTHING && rts(start + 8, 7) == NOTHING);
	new_sends(TS, start + 13, 2);
	/* and the new one's are answered */
	ack = uplink_ack(2, false);
	ack->SP = 1;
	ack->u.Packet_Uplink_Ack_Nack.UPLINK_TFI = NEW_TFI;
	pacch(ack, ACK_NACK, start + 13);
	assert(rts(start + 26, 7) == CTRL_ACK);
}

/* Everything sent, not yet acknowledged: its blocks go on being repeated with the new USF. */
static void uplink_finishing(void) {
	uint32_t fn = DATA;

	send(0x11);
	assign_uplink(NONE);
	assert(rts(fn, UL_USF) == A_DATA && (block[0] >> 2 & 15) == 0);
	assert(gprs_rlcmac_tbf_ul_state(gre()->ul_tbf) == GPRS_RLCMAC_TBF_UL_ST_FINISHED);
	uplink_assignment(TS);
	send_uplink_assignment(fn + 4, -1);
	assert(rts(fn + 17, UL_USF) == NOTHING);
	assert(rts(fn + 17, NEW_USF) == A_DATA && data_tfi() == NEW_TFI && data_bsn() == 0);
	run(0.3);
	assert(gre()->ul_tbf && !releases);
	RlcMacDownlink_t *ack = uplink_ack(1, true);
	ack->u.Packet_Uplink_Ack_Nack.UPLINK_TFI = NEW_TFI;
	pacch(ack, ACK_NACK, fn + 30);
	assert(!gre()->ul_tbf);
	silent(fn + 43, 10);
	/* One that ends gets no new resources. */
	send_uplink_assignment(fn + 43, 0);
	silent(fn + 56, 10);
}

/* EL71 A0E0E622: what is left out stays. */
static void uplink_keeps_rest(void) {
	uint32_t fn = uplink_runs(3);

	uplink_assignment(TS);
	ul.da->Exist_UPLINK_TFI_ASSIGNMENT = 0;
	ul.da->u.Timeslot_Allocation[TS].Exist = 0;
	send_uplink_assignment(fn, -1);
	assert(asked.slots == 0x80 >> TS);
	assert(rts(fn + 13, NEW_USF) == NOTHING);
	assert(rts(fn + 13, UL_USF) == A_DATA && data_tfi() == UL_TFI && block_len > 23);
}

/* Of two assignments the second counts, also when the first hasn't started. */
static void uplink_twice(void) {
	uint32_t fn = uplink_runs(3), start = fn - fn % 13 + 65;

	uplink_assignment(NEW_TS);
	ul.da->Exist_TBF_Starting_Time = 1;
	ul.da->TBF_Starting_Time = at(start);
	send_uplink_assignment(fn, -1);
	uplink_assignment(NEW_TS - 1);
	ul.da->Exist_TBF_Starting_Time = 1;
	ul.da->TBF_Starting_Time = at(start + 13);
	send_uplink_assignment(fn + 13, -1);
	old_sends(start, 2);
	silent(start + 13, 2);
	silent_on(NEW_TS, start + 13, 2);
	new_sends(NEW_TS - 1, start + 17, 3);
}

/* Refused by the port: nothing of the message is used, and its poll isn't answered. */
static void uplink_refused(void) {
	uint32_t fn = both_run(3, 12);

	uplink_assignment(TS);
	uplink_index(6);
	ul.g->Exist_Frequency_Parameters = 1;
	ul.g->Frequency_Parameters = CARRIER;
	carriers_answer = -EBUSY; /* not the downlink TBF's carriers */
	send_uplink_assignment(fn, 0);
	assert(asked.n == 2 && !asked.moves && asked.carriers);
	assert(rts(fn + 13, 7) == NOTHING);
	old_sends(fn + 17, 2);
	assert(ta_index == 12 && advance == NONE && !later.waits);
	carriers_answer = -EINVAL;
	send_uplink_assignment(fn + 26, 0);
	assert(!gre()->ul_tbf && !gre()->dl_tbf && ta_index == NONE);
	silent(fn + 39, 20);
	run(0.1);
	assert(releases == 1);
}

/* Two timeslots with the downlink's: the MS has one. */
static void uplink_other_slot(void) {
	uint32_t fn = both_run(3, 12);

	uplink_assignment(NEW_TS);
	carriers_answer = -ENOTSUP;
	send_uplink_assignment(fn, 0);
	assert(asked.slots == (0x80 >> TS | 0x80 >> NEW_TS) && !asked.moves);
	assert(!gre()->ul_tbf && !gre()->dl_tbf);
	silent(fn + 13, 20);
	silent_on(NEW_TS, fn + 13, 20);
}

/* Another phone's, other allocations, and one that isn't one. */
static void uplink_others(void) {
	uint32_t fn = uplink_runs(3);
	uint8_t garbage[23];

	uplink_assignment(TS);
	uplink_index(6);
	ul.msg.u.Packet_Uplink_Assignment.ID.u.Global_TFI.u.UPLINK_TFI = UL_TFI + 1;
	send_uplink_assignment(fn, 0);
	ul.msg.u.Packet_Uplink_Assignment.ID.UnionType = 1;
	ul.msg.u.Packet_Uplink_Assignment.ID.u.TLLI = OUR_TLLI ^ 1;
	send_uplink_assignment(fn, 0);
	uplink_assignment(TS);
	uplink_index(6);
	ul.g->UnionType = 2;
	memset(&ul.g->u, 0, sizeof(ul.g->u));
	ul.g->u.Single_Block_Allocation.TIMESLOT_NUMBER = TS;
	send_uplink_assignment(fn, 0);
	memset(garbage, 0xff, sizeof(garbage));
	garbage[0] = 0x47;
	garbage[1] = OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ASSIGNMENT << 2;
	receive(TS, fn, garbage);
	assert(!asked.n && advance == NONE && ta_index == 3 && !later.waits);
	assert(rts(fn + 13, 7) == NOTHING);
	old_sends(fn + 17, 2);
}

/* The answer to a PACKET RESOURCE REQUEST with carriers: nothing before its start, all of it there. */
static void request_answered(void) {
	uint32_t fn = request_uplink(), start = next_block(next_block(fn + 13));

	uplink_assignment(NEW_TS);
	ul.msg.u.Packet_Uplink_Assignment.ID.UnionType = 1;
	ul.msg.u.Packet_Uplink_Assignment.ID.u.TLLI = OUR_TLLI;
	ul.g->Exist_Frequency_Parameters = 1;
	ul.g->Frequency_Parameters = CARRIER;
	send_uplink_assignment(fn, 0);
	assert(asked.start == start && asked.moves && asked.carriers && ul_cfg.start == start);
	assert(rts(fn + 13, 7) == CTRL_ACK);
	silent(next_block(fn + 13), 4);
	new_sends(NEW_TS, start + 13, 0);
	assert(memchr(block, 0x22, block_len));
}

static void request_refused(void) {
	uint32_t fn = request_uplink();

	uplink_assignment(TS);
	ul.msg.u.Packet_Uplink_Assignment.ID.UnionType = 1;
	ul.msg.u.Packet_Uplink_Assignment.ID.u.TLLI = OUR_TLLI;
	ul.da->Exist_UPLINK_TFI_ASSIGNMENT = 0;
	send_uplink_assignment(fn, 0);
	assert(!gre()->ul_tbf);
	silent(fn + 13, 20);
	access_again(0x22, DATA + 1300);
}

static RlcMacDownlink_t dl;
static Packet_Downlink_Assignment_t *dla;

static void downlink_assignment(uint8_t tn) {
	memset(&dl, 0, sizeof(dl));
	dla = &dl.u.Packet_Downlink_Assignment;
	dla->ID.u.Global_TFI.UnionType = 1;
	dla->ID.u.Global_TFI.u.DOWNLINK_TFI = DL_TFI;
	dla->TIMESLOT_ALLOCATION = 0x80 >> tn;
	dla->Exist_DOWNLINK_TFI_ASSIGNMENT = 1;
	dla->DOWNLINK_TFI_ASSIGNMENT = NEW_TFI;
}

static void send_downlink_assignment(uint32_t fn, int rrbp) {
	dl.SP = rrbp >= 0;
	dl.RRBP = (uint8_t)(rrbp < 0 ? 0 : rrbp);
	pacch(&dl, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_DOWNLINK_ASSIGNMENT, fn);
}

static void downlink_block(uint8_t tn, uint32_t fn, uint8_t tfi, uint8_t bsn, bool poll) {
	uint8_t d[23];

	memset(d, 0x2b, sizeof(d));
	d[0] = poll ? 0x0f : 0x07;
	d[1] = (uint8_t)(tfi << 1);
	d[2] = (uint8_t)(bsn << 1);
	d[3] = 5 << 2 | 1;
	receive(tn, fn, d);
}

#define DL_ACK OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_DOWNLINK_ACK_NACK

/* The downlink TBF alone, after an uplink one that ended. Three blocks received. */
static uint32_t downlink_runs(void) {
	uint32_t fn = DATA;

	send(0x11);
	assign_uplink(NONE);
	assign_downlink_pacch(fn - 26, 12);
	assert(rts(fn, UL_USF) == A_DATA);
	pacch(uplink_ack(1, true), ACK_NACK, fn + 4);
	assert(!gre()->ul_tbf && gre()->dl_tbf);
	for (uint8_t i = 0; i < 3; i++)
		downlink_block(TS, fn + 13 + 13 * i, DL_TFI, i, false);
	return fn + 52;
}

/* 11.2.7, EL71 A0E0F394: with CONTROL_ACK 0 the TBF goes on, its blocks before the start included. */
static void downlink_keeps_window(void) {
	uint32_t fn = both_run(3, 12);

	downlink_block(TS, fn, DL_TFI, 1, false);
	downlink_assignment(TS);
	send_downlink_assignment(fn, 0);
	assert(asked.start == fn + 13 && asked.slots == 0x80 >> TS && !asked.moves);
	assert(rts(fn + 13, 7) == CTRL_ACK);
	downlink_block(TS, next_block(fn), DL_TFI, 2, false);
	assert(gre()->dl_tbf->dlw->v_r == 3);
	old_sends(fn + 17, 2);
	downlink_block(TS, fn + 13, NEW_TFI, 3, true);
	assert(gre()->dl_tbf->dlw->v_r == 4 && dl_cfg.start == fn + 13);
	assert(rts(fn + 26, 7) == DL_ACK);
	downlink_block(TS, fn + 26, DL_TFI, 4, true); /* another phone's */
	assert(rts(fn + 39, 7) == NOTHING);
	run(0.3);
	assert(gre()->dl_tbf && !releases);
}

/* To another timeslot and carrier: the polls before the start are answered on the old one. */
static void downlink_moves(void) {
	uint32_t fn = downlink_runs(), start = fn - fn % 13 + 65;

	downlink_assignment(NEW_TS);
	dla->Exist_Frequency_Parameters = 1;
	dla->Frequency_Parameters = CARRIER;
	dla->Exist_TBF_Starting_Time = 1;
	dla->TBF_Starting_Time = at(start);
	send_downlink_assignment(fn, 3);
	assert(asked.start == start && asked.moves && asked.carriers && asked.slots == 0x80 >> NEW_TS);
	assert(dl_cfg.start == start && dl_cfg.mask == 1 << NEW_TS);
	downlink_block(TS, fn + 4, DL_TFI, 3, true);
	assert(rts(fn + 17, 7) == DL_ACK && rts(fn + 26, 7) == CTRL_ACK);
	downlink_block(TS, start - 5, DL_TFI, 4, true); /* its poll is after the change */
	assert(rts(start + 8, 7) == NOTHING);
	silent(start, 5);
	silent_on(NEW_TS, start, 5);
	downlink_block(NEW_TS, start + 13, NEW_TFI, 5, true);
	assert(gre()->dl_tbf->dlw->v_r == 6);
	silent(start + 26, 1);
	assert(rts_on(NEW_TS, start + 26, 7) == DL_ACK);
}

/* The TBF ends while its successor waits: the channel stays, and the successor starts with its own window. */
static void downlink_successor(void) {
	uint32_t fn = downlink_runs(), start = fn - fn % 13 + 65;

	downlink_data(fn, 3, true);
	assert(rts(fn + 13, 7) == DL_ACK);
	downlink_assignment(NEW_TS);
	dla->CONTROL_ACK = 1;
	dla->Exist_TBF_Starting_Time = 1;
	dla->TBF_Starting_Time = at(start);
	send_downlink_assignment(fn + 13, 0);
	assert(rts(fn + 26, 7) == CTRL_ACK);
	run(0.15);
	assert(!gre()->dl_tbf && !releases);
	downlink_block(NEW_TS, start, NEW_TFI, 0, true);
	assert(gre()->dl_tbf && gre()->dl_tbf->dlw->v_r == 1);
	assert(rts_on(NEW_TS, start + 13, 7) == DL_ACK);
}

/* RAD2-2: CONTROL_ACK 0 after the last block. The network missed the final acknowledgement and asks for it
 * again on the new channel, later than T3192. */
static uint32_t finished_moves(void) {
	uint32_t fn = downlink_runs(), start = fn - fn % 13 + 260;

	downlink_data(fn, 3, true);
	assert(rts(fn + 13, 7) == DL_ACK && gre()->dl_tbf->dlw->v_r == 4);
	downlink_assignment(NEW_TS);
	dla->Exist_TBF_Starting_Time = 1;
	dla->TBF_Starting_Time = at(start);
	send_downlink_assignment(fn + 13, 0);
	assert(rts(fn + 26, 7) == CTRL_ACK);
	run(1);
	assert(gre()->dl_tbf && !releases);
	return start;
}

static void downlink_finished(void) {
	uint32_t start = finished_moves();

	downlink_block(NEW_TS, start + 13, NEW_TFI, 3, true);
	assert(gre()->dl_tbf->dlw->v_r == 4);
	assert(rts_on(NEW_TS, start + 26, 7) == DL_ACK);
	assert(osmo_timer_pending(&gre()->dl_tbf->t3192) && !osmo_timer_pending(&gre()->dl_tbf->t3190));
	run(1);
	assert(!gre()->dl_tbf && releases == 1);
}

static void downlink_finished_silence(void) {
	silent_on(NEW_TS, finished_moves(), 5);
	run(4.8);
	assert(gre()->dl_tbf);
	run(0.3);
	assert(!gre()->dl_tbf && releases == 1);
}

static void downlink_refused(void) {
	uint32_t fn = both_run(3, 12);

	downlink_assignment(TS); /* another phone's */
	dla->ID.u.Global_TFI.u.DOWNLINK_TFI = DL_TFI + 1;
	send_downlink_assignment(fn, 0);
	downlink_assignment(TS);
	dla->TIMESLOT_ALLOCATION = 0;
	send_downlink_assignment(fn, 0);
	assert(asked.n == 1);
	downlink_assignment(TS);
	dla->Exist_Frequency_Parameters = 1;
	dla->Frequency_Parameters = CARRIER;
	carriers_answer = -EBUSY;
	send_downlink_assignment(fn, 0);
	assert(asked.n == 2 && !asked.moves && asked.carriers);
	assert(rts(fn + 13, 7) == NOTHING && gre()->dl_tbf && gre()->ul_tbf && ta_index == 12);
	carriers_answer = -ENOTSUP;
	send_downlink_assignment(fn + 13, 0);
	assert(!gre()->dl_tbf && gre()->ul_tbf && ta_index == 3);
	assert(rts(fn + 26, 7) == NOTHING);
	old_sends(fn + 30, 2);
}

static void downlink_without_tfi(void) {
	uint32_t fn = both_run(3, 12);

	downlink_assignment(TS);
	dla->Exist_DOWNLINK_TFI_ASSIGNMENT = 0;
	send_downlink_assignment(fn, 0);
	assert(!gre()->dl_tbf && gre()->ul_tbf && ta_index == 3);
	assert(rts(fn + 13, 7) == NOTHING);
	old_sends(fn + 17, 2);
}

/* Indexes of both assignments: each waits, the old ones count until then, and a newer one goes before. */
static void index_waits(void) {
	uint32_t fn = both_run(3, 12), start = fn - fn % 13 + 65;

	uplink_assignment(TS);
	uplink_index(6);
	ul.da->Exist_TBF_Starting_Time = 1;
	ul.da->TBF_Starting_Time = at(start);
	send_uplink_assignment(fn, -1);
	assert(ta_index == 12 && later.waits && later.index == 12 && later.start == start);
	downlink_assignment(TS);
	dla->Exist_TBF_Starting_Time = 1;
	dla->TBF_Starting_Time = at(start);
	send_downlink_assignment(fn + 13, -1);
	assert(ta_index == 12 && later.waits && later.index == 6 && later.start == start);
	old_sends(start - 13, 2);
	assert(ta_index == 12);
	new_sends(TS, start, 3);
	assert(ta_index == 6);
	/* The downlink TBF ends with its index: the uplink's stays. */
	tbf_release(start + 4, UL_TFI, true, true, ABNORMAL, -1); /* another phone's by now */
	assert(gre()->ul_tbf && gre()->dl_tbf && ta_index == 6);
}

/* The downlink TBF ends before its assignment starts, and the uplink one goes on. */
static void index_waited_for(void) {
	uint32_t fn = both_run(3, 12), start = fn - fn % 13 + 65;

	downlink_assignment(TS);
	dla->Packet_Timing_Advance = (Packet_Timing_Advance_t){
	        .Exist_IndexAndtimeSlot = 1, .TIMING_ADVANCE_INDEX = 9, .TIMING_ADVANCE_TIMESLOT_NUMBER = TS};
	dla->Exist_TBF_Starting_Time = 1;
	dla->TBF_Starting_Time = at(start);
	send_downlink_assignment(fn, -1);
	assert(ta_index == 12 && later.waits && later.index == 9);
	tbf_release(fn + 13, NONE, false, true, ABNORMAL, -1);
	assert(!gre()->dl_tbf && gre()->ul_tbf && ta_index == 3);
	old_sends(start, 2);
	old_sends(start + 13, 3);
	assert(ta_index == 3);
}

/* Released before the assignment starts: nothing of it is left. */
static void released_before_start(void) {
	uint32_t fn = uplink_runs(3), start = fn - fn % 13 + 65;

	uplink_assignment(NEW_TS);
	uplink_index(6);
	ul.da->Exist_TBF_Starting_Time = 1;
	ul.da->TBF_Starting_Time = at(start);
	send_uplink_assignment(fn, -1);
	tbf_release(fn + 13, UL_TFI, true, false, ABNORMAL, 0);
	assert(rts(fn + 26, 7) == CTRL_ACK);
	assert(!gre()->ul_tbf && ta_index == NONE && (!later.waits || later.index == NONE));
	silent_on(NEW_TS, start, 5);
	silent(start, 5);
	run(0.3);
	assert(releases == 1);
}

/* RAD2-6, 11.2.31: PACKET TIMESLOT RECONFIGURE, both directions at once. */
static RlcMacDownlink_t both;
static PTR_GPRS_t *ptr;
static Common_Timeslot_Reconfigure_t *ptc;

static void reconfiguration(uint8_t tn) {
	Packet_Timeslot_Reconfigure_t *m = &both.u.Packet_Timeslot_Reconfigure;

	memset(&both, 0, sizeof(both));
	m->Global_TFI.UnionType = 1;
	m->Global_TFI.u.DOWNLINK_TFI = DL_TFI;
	ptr = &m->u.PTR_GPRS_Struct;
	ptc = &ptr->Common_Timeslot_Reconfigure_Data;
	ptr->CHANNEL_CODING_COMMAND = 1;
	ptc->Exist_DOWNLINK_TFI_ASSIGNMENT = ptc->Exist_UPLINK_TFI_ASSIGNMENT = 1;
	ptc->DOWNLINK_TFI_ASSIGNMENT = NEW_TFI + 1;
	ptc->UPLINK_TFI_ASSIGNMENT = NEW_TFI;
	ptc->DOWNLINK_TIMESLOT_ALLOCATION = 0x80 >> tn;
	ptr->u.Dynamic_Allocation.u.Timeslot_Allocation[tn].Exist = 1;
	ptr->u.Dynamic_Allocation.u.Timeslot_Allocation[tn].USF_TN = NEW_USF;
}

static void send_reconfiguration(uint32_t fn, int rrbp) {
	both.SP = rrbp >= 0;
	both.RRBP = (uint8_t)(rrbp < 0 ? 0 : rrbp);
	pacch(&both, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_TIMESLOT_RECONFIGURE, fn);
}

/* To other carriers and another timeslot, at a starting time: both TBFs go on there, with their windows. */
static void reconfigure_moves(void) {
	uint32_t fn = both_run(3, 12), start = fn - fn % 13 + 65;
	Global_Packet_Timing_Advance_t *ta;

	reconfiguration(NEW_TS);
	ptc->Exist_Frequency_Parameters = 1;
	ptc->Frequency_Parameters = CARRIER;
	ta = &ptc->Global_Packet_Timing_Advance;
	ta->Exist_TIMING_ADVANCE_VALUE = 1;
	ta->TIMING_ADVANCE_VALUE = 21;
	ta->Exist_UPLINK_TIMING_ADVANCE = ta->Exist_DOWNLINK_TIMING_ADVANCE = 1;
	ta->UPLINK_TIMING_ADVANCE_INDEX = 6;
	ta->UPLINK_TIMING_ADVANCE_TIMESLOT_NUMBER = ta->DOWNLINK_TIMING_ADVANCE_TIMESLOT_NUMBER = NEW_TS;
	ta->DOWNLINK_TIMING_ADVANCE_INDEX = 8;
	ptr->u.Dynamic_Allocation.Exist_TBF_Starting_Time = 1;
	ptr->u.Dynamic_Allocation.TBF_Starting_Time = at(start);
	send_reconfiguration(fn, 0);
	assert(asked.start == start && asked.moves && asked.carriers && asked.slots == 0x80 >> NEW_TS);
	assert(ul_cfg.start == start && ul_cfg.mask == 1 << NEW_TS && ul_cfg.usf == NEW_USF);
	assert(dl_cfg.start == start && dl_cfg.mask == 1 << NEW_TS);
	assert(advance == 21 && advance_start == start && ta_index == 12);
	assert(rts(fn + 13, 7) == CTRL_ACK);
	old_sends(fn + 17, 2);
	downlink_block(TS, start - 5, DL_TFI, 1, true);
	assert(ta_index == 12);
	assert(rts(start + 8, 7) == NOTHING); /* the poll of the old carrier */
	silent(start, 5);
	assert(ta_index == 8 && ta_index_tn == NEW_TS);
	new_sends(NEW_TS, start + 13, 3);
	downlink_block(NEW_TS, start + 13, NEW_TFI + 1, 2, true);
	assert(gre()->dl_tbf->dlw->v_r == 3);
	assert(rts_on(NEW_TS, start + 26, 7) == DL_ACK);
	run(0.3);
	assert(gre()->ul_tbf && gre()->dl_tbf && !releases);
}

/* On the same timeslot from the third block on, the TFIs left out; named by the uplink TFI. */
static void reconfigure_usf(void) {
	uint32_t fn = both_run(3, 12);

	reconfiguration(TS);
	both.u.Packet_Timeslot_Reconfigure.Global_TFI.UnionType = 0;
	both.u.Packet_Timeslot_Reconfigure.Global_TFI.u.UPLINK_TFI = UL_TFI;
	ptc->Exist_DOWNLINK_TFI_ASSIGNMENT = ptc->Exist_UPLINK_TFI_ASSIGNMENT = 0;
	send_reconfiguration(fn, 1);
	assert(asked.start == fn + 13 && ul_cfg.start == fn + 13);
	downlink_block(TS, next_block(fn), DL_TFI, 1, false);
	assert(rts(fn + 13, UL_USF) == NOTHING);
	assert(rts(fn + 13, NEW_USF) == A_DATA && data_tfi() == UL_TFI && block_len > 23);
	assert(rts(fn + 17 + (fn % 13 > 7), 7) == CTRL_ACK);
	downlink_block(TS, fn + 13, DL_TFI, 2, true);
	assert(gre()->dl_tbf->dlw->v_r == 3);
	assert(rts(fn + 26, 7) == DL_ACK && ta_index == NONE);
}

/* The answer to an uplink request in the downlink TBF's acknowledgement. */
static void reconfigure_request(void) {
	uint32_t fn = downlink_runs();

	send(0x22);
	downlink_block(TS, fn, DL_TFI, 3, true);
	assert(rts(fn + 13, 7) == DL_ACK && gre()->ul_tbf);
	reconfiguration(TS);
	send_reconfiguration(fn + 26, 0);
	assert(rts(fn + 39, 7) == CTRL_ACK);
	assert(rts(fn + 43, NEW_USF) == A_DATA && data_tfi() == NEW_TFI && memchr(block, 0x22, block_len));
	downlink_block(TS, fn + 39, NEW_TFI + 1, 4, false);
	assert(gre()->dl_tbf->dlw->v_r == 5);
}

/* A downlink TBF besides the uplink one, which goes on. */
static void reconfigure_new_downlink(void) {
	uint32_t fn = uplink_runs(3);

	reconfiguration(TS);
	both.u.Packet_Timeslot_Reconfigure.Global_TFI.UnionType = 0;
	both.u.Packet_Timeslot_Reconfigure.Global_TFI.u.UPLINK_TFI = UL_TFI;
	send_reconfiguration(fn, -1);
	new_sends(TS, fn + 13, 2);
	downlink_block(TS, fn + 13, NEW_TFI + 1, 0, true);
	assert(gre()->dl_tbf->dlw->v_r == 1);
	assert(rts(fn + 26, 7) == DL_ACK);
}

/* Nothing usable in it: both TBFs end, and it isn't acknowledged. */
static void reconfigure_ends(unsigned what) {
	uint32_t fn = what == 1 ? uplink_runs(3) : both_run(3, 12);

	reconfiguration(TS);
	if (what == 0) {
		ptc->DOWNLINK_TIMESLOT_ALLOCATION = 0;
	} else if (what == 1) {
		both.u.Packet_Timeslot_Reconfigure.Global_TFI.UnionType = 0;
		both.u.Packet_Timeslot_Reconfigure.Global_TFI.u.UPLINK_TFI = UL_TFI;
		ptc->Exist_DOWNLINK_TFI_ASSIGNMENT = 0;
	} else if (what == 2) {
		ptr->u.Dynamic_Allocation.u.Timeslot_Allocation[TS].Exist = 0;
	} else {
		carriers_answer = -ENOTSUP;
	}
	send_reconfiguration(fn, 0);
	assert(!gre()->ul_tbf && !gre()->dl_tbf && ta_index == NONE);
	silent(fn + 13, 20);
	silent_on(NEW_TS, fn + 13, 20);
	run(0.1);
	assert(releases == 1);
}

static void reconfigure_no_downlink_slot(void) { reconfigure_ends(0); }
static void reconfigure_no_downlink_tfi(void) { reconfigure_ends(1); }
static void reconfigure_no_uplink_slot(void) { reconfigure_ends(2); }
static void reconfigure_unusable(void) { reconfigure_ends(3); }

/* Another phone's, an EGPRS one, one that isn't one, and one for an MS without an uplink TBF. */
static void reconfigure_others(void) {
	uint32_t fn = both_run(3, 12);
	uint8_t garbage[23];

	reconfiguration(TS);
	both.u.Packet_Timeslot_Reconfigure.Global_TFI.u.DOWNLINK_TFI = DL_TFI + 1;
	send_reconfiguration(fn, 0);
	reconfiguration(TS);
	both.u.Packet_Timeslot_Reconfigure.UnionType = 1;
	memset(&both.u.Packet_Timeslot_Reconfigure.u, 0, sizeof(both.u.Packet_Timeslot_Reconfigure.u));
	send_reconfiguration(fn, 0);
	memset(garbage, 0xff, sizeof(garbage));
	garbage[0] = 0x47;
	garbage[1] = OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_TIMESLOT_RECONFIGURE << 2;
	receive(TS, fn, garbage);
	assert(asked.n == 1 && ta_index == 12);
	assert(rts(fn + 13, 7) == NOTHING);
	old_sends(fn + 17, 2);
	assert(gre()->dl_tbf);
}

int main(int argc, char **argv) {
	static const struct log_info_cat cats[] = {{.name = "DRLCMAC", .enabled = 1, .loglevel = LOGL_FATAL}};
	static const struct log_info logs = {.cat = cats, .num_cat = 1};
	static const struct {
		const char *name;
		void (*run)(void);
	} tests[] = {
#define T(name) {#name, name}
		T(index_downlink_ends), T(index_uplink_ends), T(index_new_uplink), T(index_both_end),
		T(index_downlink_again),
		T(release_uplink), T(release_uplink_polled), T(release_poll_lost),
		T(release_uplink_of_both), T(release_downlink), T(release_downlink_alone),
		T(release_uplink_normal), T(release_uplink_at_once), T(release_others),
		T(slot_released), T(slot_kept),
		T(window_lost), T(window_acknowledged), T(window_lost_both),
		T(n3102_cell_lost), T(n3102_recovers), T(n3102_new_cell), T(n3102_off), T(n3102_not_sent),
		T(reject_request), T(reject_without_wait), T(reject_new_cell),
		T(reject_in_downlink), T(reject_others),
		T(uplink_moves), T(uplink_new_usf), T(uplink_starts_later), T(uplink_polls_left),
		T(uplink_finishing), T(uplink_keeps_rest), T(uplink_twice), T(uplink_refused),
		T(uplink_other_slot), T(uplink_others), T(request_answered), T(request_refused),
		T(downlink_keeps_window), T(downlink_moves), T(downlink_successor), T(downlink_refused),
		T(downlink_finished), T(downlink_finished_silence),
		T(downlink_without_tfi), T(index_waits), T(index_waited_for), T(released_before_start),
		T(reconfigure_moves), T(reconfigure_usf), T(reconfigure_request), T(reconfigure_new_downlink),
		T(reconfigure_no_downlink_slot), T(reconfigure_no_downlink_tfi), T(reconfigure_no_uplink_slot),
		T(reconfigure_unusable), T(reconfigure_others),
	};

	assert(argc == 2);
	osmo_clock_override_enable(CLOCK_MONOTONIC, true);
	*osmo_clock_override_gettimespec(CLOCK_MONOTONIC) = (struct timespec){.tv_sec = 1000};
	osmo_gettimeofday_override = true;
	osmo_gettimeofday_override_time = (struct timeval){.tv_sec = 1000};
	osmo_init_logging2(talloc_named_const(NULL, 1, "test_packet_order"), &logs);
	for (int c = OSMO_GPRS_RLCMAC_LOGC_RLCMAC; c <= OSMO_GPRS_RLCMAC_LOGC_TBFDL; c++)
		osmo_gprs_rlcmac_set_log_cat(c, 0);
	assert(!osmo_gprs_rlcmac_init(OSMO_GPRS_RLCMAC_LOCATION_MS));
	osmo_gprs_rlcmac_prim_set_up_cb(up, NULL);
	osmo_gprs_rlcmac_prim_set_down_cb(down, NULL);
	assert(!osmo_gprs_rlcmac_prim_upper_down(osmo_gprs_rlcmac_prim_alloc_gmmrr_assign_req(0xffffffffu, OUR_TLLI)));
	for (unsigned i = 0; i < ARRAY_SIZE(tests); i++) {
		if (strcmp(tests[i].name, argv[1]))
			continue;
		tests[i].run();
		return 0;
	}
	return 2;
}
