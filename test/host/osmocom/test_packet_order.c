/* SPDX-License-Identifier: MIT */
/*
 * What RLC/MAC still sends after the messages and timers that end or move a TBF: the phone may use a
 * block, a carrier or a timing advance index only while they are its own. Every message comes as it is
 * coded on the air. Layer 1's side of a change is in test_l1_bridge.c and test_l1_pdch_switch.c.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/timer_compat.h>
#include <osmocom/gprs/rlcmac/csn1_defs.h>
#include <osmocom/gprs/rlcmac/gre.h>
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

void osmo_l23_packet_ta_index(uint8_t index, uint8_t tn, bool wide) {
	ta_index = index;
	ta_index_tn = tn;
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
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(tn, fn, usf));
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
static void silent(uint32_t fn, unsigned blocks) {
	for (; blocks; blocks--, fn = next_block(fn))
		for (uint8_t usf = 0; usf < 8; usf++)
			assert(rts(fn, usf) == NOTHING);
}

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

static void pacch_on(uint8_t tn, RlcMacDownlink_t *msg, uint8_t type, uint32_t fn) {
	uint8_t data[23];
	struct bitvec v = {.data = data, .data_len = sizeof(data)};

	memset(data, 0x2b, sizeof(data));
	msg->PAYLOAD_TYPE = 1;
	msg->USF = 7;
	msg->u.MESSAGE_TYPE = type;
	assert(osmo_gprs_rlcmac_encode_downlink(&v, msg) == 0);
	osmo_gprs_rlcmac_prim_lower_up(
	        osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(tn, fn, 0, 0, 0, data, sizeof(data)));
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
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, fn, 0, 0, 0, d, sizeof(d)));
}

/* One in the middle that asks for an acknowledgement 13 frames later. */
static void downlink_data_polled(uint32_t fn, unsigned bsn) {
	uint8_t d[23];

	memset(d, 0x2b, sizeof(d));
	d[0] = 0x0f;
	d[1] = DL_TFI << 1;
	d[2] = (uint8_t)(bsn << 1);
	d[3] = 5 << 2 | 1;
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, fn, 0, 0, 0, d, sizeof(d)));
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
	run(0.1);
	assert(gre()->dl_tbf && ta_index == 7);
	assign_downlink_pacch(fn + 13, NONE);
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

/* RAD2-7, TS 44.060 7.1.3.2.2, 8.1.1.1.3a and 11.2.1: PACKET ACCESS REJECT. The entry before ours is
 * another phone's. wait: in s, or with fine in units of 20 ms; negative: none. */
void osmo_l23_rlcmac_new_cell(void) __attribute__((weak));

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
	osmo_gprs_rlcmac_prim_lower_up(
	        osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, fn, 0, 0, 0, garbage, sizeof(garbage)));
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
		T(reject_request), T(reject_without_wait), T(reject_new_cell),
		T(reject_in_downlink), T(reject_others),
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
