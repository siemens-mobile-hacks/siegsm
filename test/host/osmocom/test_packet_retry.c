/* SPDX-License-Identifier: MIT */
/*
 * RLC/MAC when the packet access or the uplink fails, and with messages that make no sense
 * (patches/rlcmac-access-retry.patch, rlcmac-invalid-messages.patch, rlcmac-llc-queue.patch). The
 * layer below is a model of the packet radio resource FSM's states; test_grr.c checks the real one.
 */
#include <assert.h>
#include <string.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/timer_compat.h>
#include <osmocom/gprs/rlcmac/csn1_defs.h>
#include <osmocom/gprs/rlcmac/gre.h>
#include <osmocom/gprs/rlcmac/llc_queue.h>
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
#define KEEP     0xffu

static enum { NOT_READY, IDLE, ACCESS, TRANSFER } grr = IDLE;
static unsigned requests, releases, delivered;
static double now, grr_until;

void osmo_l23_rlcmac_leave_channel(void);
static uint8_t block[64], block_len, advance = KEEP;
static size_t delivered_len;

void osmo_l23_packet_ta(uint8_t ta) { advance = ta; }

static struct gprs_rlcmac_entity *gre(void) {
	return llist_first_entry(&g_rlcmac_ctx->gre_list, struct gprs_rlcmac_entity, entry);
}

static int up(struct osmo_gprs_rlcmac_prim *p, void *data) {
	if (p->oph.sap == OSMO_GPRS_RLCMAC_SAP_GRR) {
		delivered++;
		delivered_len = p->grr.ll_pdu_len;
	}
	return 0;
}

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
		releases++;
		return 0;
	case OSMO_GPRS_RLCMAC_L1CTL_PDCH_DATA:
		if (grr != TRANSFER)
			return -1;
		block_len = p->l1ctl.pdch_data_req.data_len;
		memcpy(block, p->l1ctl.pdch_data_req.data, block_len);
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

/* What goes out in the uplink block at fn, in octets (0: nothing). */
static unsigned rts(uint32_t fn, uint8_t usf) {
	block_len = 0;
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(TS, fn, usf));
	return block_len;
}

static bool data_sent(uint32_t fn) { return rts(fn, UL_USF) && !(block[0] & 0xc0); }

static void send_len(const uint8_t *llc, size_t len) {
	struct osmo_gprs_rlcmac_prim *p = osmo_gprs_rlcmac_prim_alloc_grr_unitdata_req(OUR_TLLI, (uint8_t *)llc, len);

	p->grr.unitdata_req.sapi = OSMO_GPRS_RLCMAC_LLC_SAPI_SNDCP3;
	p->grr.unitdata_req.radio_prio = 1;
	assert(osmo_gprs_rlcmac_prim_upper_down(p) == 0);
}

static void send(uint8_t mark) {
	const uint8_t llc[10] = {0x01, 0xc0, mark};
	send_len(llc, sizeof(llc));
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

/* An IMMEDIATE ASSIGNMENT's rest octets start at octet 12, their padding is 0x2b. */
static void assign_uplink(void) {
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x10, 0x0f, 0x02, 0x00, 0x78, 0x25, 0xa0, 33, 0x00};

	memset(ia + 12, 0x2b, sizeof(ia) - 12);
	out = ia;
	bit = 96;
	put(3, 2);  /* HH */
	put(0, 2);  /* a packet uplink assignment */
	put(1, 1);  /* with a TFI */
	put(UL_TFI, 5);
	put(0, 2);  /* no polling, dynamic allocation */
	put(UL_USF, 3);
	put(0, 14); /* CS-1, no alpha, gamma 0, no starting time */
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(CCCH, ia));
	assert(grr == TRANSFER);
}

/* A single block for the PACKET RESOURCE REQUEST at frame 6391. */
static void assign_single_block(void) {
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x10, 0x0f, 0x02, 0x00, 0x78, 0x25, 0xa0, 33, 0x00,
	                  0xc0, 0x09, 0x10, 0xab, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b};

	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(CCCH, ia));
	assert(rts(6391, 7) == 23);
}

static void assign_downlink(void) {
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x30, 0x0f, 0x02, 0x00, 0x7d, 0x9a, 0x88, 17, 0x00};

	memset(ia + 12, 0x2b, sizeof(ia) - 12);
	out = ia;
	bit = 96;
	put(13, 4);
	put(OUR_TLLI, 32);
	put(1, 1);
	put(DL_TFI, 5);
	put(0, 8); /* acknowledged, no alpha, gamma 0, no polling */
	put(1, 1); /* TA_VALID */
	put(0, 3);
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(CCCH, ia));
	assert(gre()->dl_tbf);
}

static void pacch(RlcMacDownlink_t *msg, uint8_t type, uint32_t fn) {
	uint8_t data[23];
	struct bitvec v = {.data = data, .data_len = sizeof(data)};

	memset(data, 0x2b, sizeof(data));
	msg->PAYLOAD_TYPE = 1;
	msg->USF = 7;
	msg->u.MESSAGE_TYPE = type;
	assert(osmo_gprs_rlcmac_encode_downlink(&v, msg) == 0);
	osmo_gprs_rlcmac_prim_lower_up(
	        osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, fn, 0, 0, 0, data, sizeof(data)));
}

static void uplink_ack(RlcMacDownlink_t *msg, uint8_t tfi, uint8_t ssn, bool final, uint32_t fn) {
	Packet_Uplink_Ack_Nack_t *ack = &msg->u.Packet_Uplink_Ack_Nack;
	Ack_Nack_Description_t *d = &ack->u.PU_AckNack_GPRS_Struct.Ack_Nack_Description;

	ack->UPLINK_TFI = tfi;
	d->FINAL_ACK_INDICATION = final;
	d->STARTING_SEQUENCE_NUMBER = ssn;
	memset(d->RECEIVED_BLOCK_BITMAP, 0xff, sizeof(d->RECEIVED_BLOCK_BITMAP));
	pacch(msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ACK_NACK, fn);
}

static void assign_slot(bool slot) {
	RlcMacDownlink_t msg = {.SP = 1};
	Packet_Uplink_Assignment_t *a = &msg.u.Packet_Uplink_Assignment;
	Dynamic_Allocation_t *d = &a->u.PUA_GPRS_Struct.u.Dynamic_Allocation;

	a->ID.UnionType = 1;
	a->ID.u.TLLI = OUR_TLLI;
	a->u.PUA_GPRS_Struct.UnionType = 1;
	d->UnionType = 1;
	d->Exist_UPLINK_TFI_ASSIGNMENT = 1;
	d->UPLINK_TFI_ASSIGNMENT = UL_TFI;
	d->u.Timeslot_Allocation_Power_Ctrl_Param.Slot[TS].Exist = slot;
	d->u.Timeslot_Allocation_Power_Ctrl_Param.Slot[TS].USF_TN = UL_USF;
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ASSIGNMENT, 6422);
}

/* A CS-1 data block inside an LLC frame, or with an LI the frame's last octets and padding. */
static void downlink_data(unsigned bsn, unsigned last_octets) {
	uint8_t d[23];

	memset(d, 0x41, sizeof(d));
	d[0] = 0x07;
	d[1] = DL_TFI << 1;
	d[2] = (uint8_t)((bsn & 127) << 1 | !last_octets);
	if (last_octets)
		d[3] = (uint8_t)(last_octets << 2 | 1);
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(
	        TS, DATA + bsn / 3 * 13 + bsn % 3 * 4 + (bsn % 3 == 2), 0, 0, 0, d, sizeof(d)));
}

static void first_block_again(uint32_t fn, const uint8_t *first) {
	assert(gre()->ul_tbf && requests == 2 && grr == ACCESS);
	assign_uplink();
	assert(data_sent(fn) && !memcmp(block, first, 23));
}

/* No answer to the access: it is asked for again as often as the CCCH is back, for the same frame. */
static void unanswered(void) {
	send(0x11);
	for (unsigned i = 1; i < 12; i++) {
		assert(requests == i && grr == ACCESS);
		run(1.12);
	}
	assign_uplink();
	assert(data_sent(DATA) && memchr(block, 0x11, block_len));
}

/* The last TBF is over; the channel goes 28 ms later. */
static void end_uplink(void) {
	RlcMacDownlink_t ack = {0};

	send(0x11);
	assign_uplink();
	assert(data_sent(DATA));
	uplink_ack(&ack, UL_TFI, 1, true, DATA + 13);
	assert(!gre()->ul_tbf && grr == TRANSFER && !releases);
}

static void window(void) {
	end_uplink();
	send(0x22);
	run(0.05);
	assert(releases == 1);
	run(0.3);
	assert(requests == 2 && grr == ACCESS);
	assign_uplink();
	assert(data_sent(DATA + 104) && memchr(block, 0x22, block_len));
}

static void assign_downlink_pacch(uint32_t fn) {
	RlcMacDownlink_t msg = {0};
	Packet_Downlink_Assignment_t *a = &msg.u.Packet_Downlink_Assignment;

	a->ID.UnionType = 1;
	a->ID.u.TLLI = OUR_TLLI;
	a->TIMESLOT_ALLOCATION = 0x80 >> TS;
	a->Exist_DOWNLINK_TFI_ASSIGNMENT = 1;
	a->DOWNLINK_TFI_ASSIGNMENT = DL_TFI;
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_DOWNLINK_ASSIGNMENT, fn);
	assert(gre()->dl_tbf);
}

static void reassigned(void) {
	end_uplink();
	assign_downlink_pacch(DATA + 17);
	run(0.1);
	assert(gre()->dl_tbf && !releases && grr == TRANSFER);
}

/* The final ack offers a new TBF, and the answer to the PACKET RESOURCE REQUEST is lost. */
static void tbf_est(void) {
	RlcMacDownlink_t ack = {.SP = 1};
	PU_AckNack_GPRS_t *n = &ack.u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct;

	send(0x11);
	assign_uplink();
	assert(data_sent(DATA));
	send(0x22);
	n->Exist_AdditionsR99 = 1;
	n->AdditionsR99.TBF_EST = 1;
	uplink_ack(&ack, UL_TFI, 1, true, DATA + 13);
	assert(rts(DATA + 26, 7) == 23 && gre()->ul_tbf && requests == 1);
	run(6);
	assert(releases == 1 && requests > 1);
	if (grr != ACCESS)
		run(0.3);
	assign_uplink();
	assert(data_sent(DATA + 104) && memchr(block, 0x22, block_len));
}

static void t3164(void) {
	send(0x11);
	assign_uplink();
	run(5.4);
	assert(releases == 1 && gre()->ul_tbf && requests == 2 && grr == ACCESS);
	assign_uplink();
	assert(data_sent(DATA) && memchr(block, 0x11, block_len));
}

/* TS 44.060 8.7.2: the downlink TBF goes with the channel. */
static void both_directions(void) {
	send(0x11);
	assign_uplink();
	assign_downlink_pacch(DATA - 26);
	run(3);
	downlink_data(0, 0);
	assert(gre()->dl_tbf && gre()->ul_tbf);
	run(2.4);
	assert(!gre()->dl_tbf && gre()->ul_tbf && releases == 1 && requests == 2);
}

/* The last block of a downlink TBF, polled. Its answer asks for an uplink TBF when data waits. */
static void downlink_final(uint32_t fn) {
	uint8_t d[23];

	memset(d, 0x2b, sizeof(d));
	d[0] = 0x0f; /* S/P, RRBP 0: 13 frames on */
	d[1] = DL_TFI << 1 | 1;
	d[2] = 0;
	d[3] = 5 << 2 | 1;
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, fn, 0, 0, 0, d, sizeof(d)));
	assert(rts(fn + 13, 7) == 23 && gre()->dl_tbf);
}

/* TS 44.060 8.1.2.5: the request in a PACKET DOWNLINK ACK/NACK got no answer and the downlink TBF is
 * over (T3192, 0 here): the access goes to the CCCH, not only after T3168 (5 s). */
static void downlink_gone(void) {
	assign_downlink();
	send(0x11);
	downlink_final(DATA);
	assert(gre()->ul_tbf && !requests);
	run(0.8);
	assert(!gre()->dl_tbf && releases == 1 && requests == 1 && grr == ACCESS);
	assign_uplink();
	assert(data_sent(DATA + 520) && memchr(block, 0x11, block_len));
}

/* It was answered in time: the assigned uplink TBF stays when the downlink TBF goes. */
static void downlink_answered(void) {
	assign_downlink();
	send(0x11);
	downlink_final(DATA);
	assign_slot(true);
	run(1);
	assert(!gre()->dl_tbf && gre()->ul_tbf && !releases && !requests);
}

/* The blocks go on, without an acknowledgement, until T3166 (5 s); T3180 doesn't expire. */
static void unacknowledged(uint32_t fn) {
	for (unsigned i = 1; i <= 5; i++) {
		assert(data_sent(fn + 208 * (i - 1)));
		run(1);
	}
	run(0.02);
}

static void t3166(void) {
	uint8_t first[23];

	send(0x11);
	assign_uplink();
	unacknowledged(DATA);
	memcpy(first, block, sizeof(first));
	send(0x22);
	assert(releases == 1);
	run(0.3);
	first_block_again(DATA + 1300, first);
}

static void n3104(void) {
	uint8_t first[23];
	uint32_t fn = DATA;

	send(0x11);
	assign_uplink();
	assert(data_sent(fn));
	memcpy(first, block, sizeof(first));
	while (!releases) {
		fn += 13;
		rts(fn, UL_USF);
		run(0.02);
		assert(fn < DATA + 13 * 100);
	}
	run(0.25);
	first_block_again(fn + 104, first);
	/* T3180 of the first channel is over with it. */
	run(4.9);
	assert(gre()->ul_tbf && releases == 1);
}

/* TS 44.060 7.1.4: a TBF gets four accesses. */
static void four_times(void) {
	struct gprs_rlcmac_ul_tbf *tbf;

	send(0x11);
	tbf = gre()->ul_tbf;
	for (unsigned i = 1; i <= 4; i++) {
		assert(requests == i && gre()->ul_tbf == tbf);
		assign_uplink();
		unacknowledged(DATA + i * 1300);
		run(0.3);
	}
	assert(!gre()->ul_tbf && requests == 4 && releases == 4);
	run(20);
	assert(requests == 4);
}

static void other_tlli(void) {
	RlcMacDownlink_t ack = {0};
	Common_Uplink_Ack_Nack_Data_t *c = &ack.u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct.Common_Uplink_Ack_Nack_Data;
	uint8_t first[23];

	send(0x11);
	assign_uplink();
	assert(data_sent(DATA));
	memcpy(first, block, sizeof(first));
	c->Exist_CONTENTION_RESOLUTION_TLLI = 1;
	c->CONTENTION_RESOLUTION_TLLI = OUR_TLLI ^ 1;
	uplink_ack(&ack, UL_TFI, 1, true, DATA + 13);
	assert(releases == 1);
	run(0.3);
	first_block_again(DATA + 104, first);
	/* Ours ends it well. */
	c->CONTENTION_RESOLUTION_TLLI = OUR_TLLI;
	uplink_ack(&ack, UL_TFI, 1, true, DATA + 117);
	assert(!gre()->ul_tbf && releases == 1);
}

static void no_slot(void) {
	send(0x11);
	assign_single_block();
	assign_slot(false);
	assert(!gre()->ul_tbf);
	for (uint32_t fn = 6435; fn < 6500; fn += 13)
		assert(!rts(fn, 7));
	run(0.4);
	assert(requests == 2);
	assign_single_block();
	assign_slot(true);
	for (uint32_t fn = 6435; fn < 6500; fn += 13)
		rts(fn, UL_USF);
	assert(!(block[0] & 0xc0) && memchr(block, 0x11, block_len));
}

static void early_ack(void) {
	RlcMacDownlink_t ack = {0};

	send(0x11);
	assign_uplink();
	uplink_ack(&ack, UL_TFI, 1, true, DATA - 26);
	assert(gre()->ul_tbf);
	assert(data_sent(DATA) && memchr(block, 0x11, block_len));
}

/* A CS-1 block has 20 octets of LLC data, or 19 with an LI. */
static void endless(void) {
	const unsigned longest = GPRS_RLCMAC_LLC_PDU_MAX_LEN;
	unsigned bsn = 0, i;

	assign_downlink();
	for (i = 0; i < longest / 20; i++)
		downlink_data(bsn++, 0);
	downlink_data(bsn++, longest % 20);
	assert(delivered == 1 && delivered_len == longest);
	for (i = 0; i < 120; i++)
		downlink_data(bsn++, 0);
	downlink_data(bsn++, 5);
	assert(delivered == 1);
	downlink_data(bsn++, 6);
	assert(delivered == 2 && delivered_len == 6);
}

/* Another mobile's TFI 0 while ours is still to come. */
static void other_tfi(void) {
	RlcMacDownlink_t ack = {0};
	Common_Uplink_Ack_Nack_Data_t *c = &ack.u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct.Common_Uplink_Ack_Nack_Data;

	send(0x11);
	assign_single_block();
	advance = KEEP;
	c->Exist_Packet_Timing_Advance = 1;
	c->Packet_Timing_Advance.Exist_TIMING_ADVANCE_VALUE = 1;
	c->Packet_Timing_Advance.TIMING_ADVANCE_VALUE = 40;
	uplink_ack(&ack, 0, 1, false, 6422);
	assert(advance == KEEP);

	RlcMacDownlink_t msg = {0};
	Packet_Power_Control_Timing_Advance_t *p = &msg.u.Packet_Power_Control_Timing_Advance;
	p->UnionType = 1;
	p->u.GlobalTimingOrPower.u.Global_Packet_Timing_Advance.Exist_TIMING_ADVANCE_VALUE = 1;
	p->u.GlobalTimingOrPower.u.Global_Packet_Timing_Advance.TIMING_ADVANCE_VALUE = 41;
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_POWER_CONTROL_TIMING_ADVANCE, 6426);
	assert(advance == KEEP);
}

static void enqueue(struct gprs_rlcmac_llc_queue *q, uint8_t mark, unsigned len) {
	uint8_t llc[500] = {mark};
	assert(!gprs_rlcmac_llc_queue_enqueue(q, llc, len, OSMO_GPRS_RLCMAC_LLC_SAPI_SNDCP3,
	                                      GPRS_RLCMAC_RADIO_PRIORITY_1));
}

/* Frames that waited too long: some are dropped, the others come out whole and in order. */
static void codel(void) {
	struct gprs_rlcmac_llc_queue *q = gre()->llc_queue;
	unsigned taken = 0;
	int last = -1;
	struct msgb *msg;

	for (unsigned i = 0; i < 60; i++)
		enqueue(q, (uint8_t)i, 500);
	run(1);
	while ((msg = gprs_rlcmac_llc_queue_dequeue(q, true))) {
		assert(msgb_length(msg) == 500 && msg->data[0] > last);
		last = msg->data[0];
		msgb_free(msg);
		taken++;
		run(0.5);
	}
	assert(taken > 20 && taken < 60 && last == 59 && gprs_rlcmac_llc_queue_size(q) == 0);
}

static void countdown_queue(void) {
	const struct gprs_rlcmac_llc_queue *first = gre()->llc_queue;

	assert(first->use_codel);
	end_uplink();
	assert(gre()->llc_queue != first && gre()->llc_queue->use_codel);
	for (unsigned i = 0; i < ARRAY_SIZE(first->pq); i++)
		for (unsigned j = 0; j < ARRAY_SIZE(first->pq[i]); j++)
			assert(timespecisset(&gre()->llc_queue->pq[i][j].codel_state.interval));
}

/* What a countdown leaves goes in front of what came since, in the order it had. */
static void order(void) {
	struct gprs_rlcmac_llc_queue *q = gre()->llc_queue, *old = gprs_rlcmac_llc_queue_alloc(gre());

	enqueue(old, 1, 10);
	enqueue(old, 2, 10);
	enqueue(old, 3, 10);
	enqueue(q, 4, 10);
	gprs_rlcmac_llc_queue_merge_prepend(q, old);
	gprs_rlcmac_llc_queue_free(old);
	for (uint8_t i = 1; i <= 4; i++) {
		struct msgb *msg = gprs_rlcmac_llc_queue_dequeue(q, false);
		assert(msg && msg->data[0] == i);
		msgb_free(msg);
	}
	assert(gprs_rlcmac_llc_queue_size(q) == 0);
}

/* A call or another cell ends both directions, with a poll and an assignment outstanding. What
 * waits goes out after the next access. */
static void leave(void) {
	RlcMacDownlink_t msg = {.SP = 1};
	Packet_Downlink_Assignment_t *a = &msg.u.Packet_Downlink_Assignment;

	send(0x11);
	assign_uplink();
	assert(data_sent(DATA));
	a->ID.UnionType = 1;
	a->ID.u.TLLI = OUR_TLLI;
	a->TIMESLOT_ALLOCATION = 0x80 >> TS;
	a->Exist_DOWNLINK_TFI_ASSIGNMENT = 1;
	a->DOWNLINK_TFI_ASSIGNMENT = DL_TFI;
	a->Exist_TBF_Starting_Time = 1;
	a->TBF_Starting_Time.UnionType = 1;
	a->TBF_Starting_Time.u.k = 100;
	pacch(&msg, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_DOWNLINK_ASSIGNMENT, DATA);
	assert(gre()->dl_tbf_dl_ass_fsm.fi->state != GPRS_RLCMAC_TBF_DL_ASS_ST_IDLE);
	send(0x22);
	osmo_l23_rlcmac_leave_channel();
	assert(!gre()->ul_tbf && !gre()->dl_tbf && releases == 1 && grr == NOT_READY);
	assert(!rts(DATA + 13, 7) && !rts(DATA + 13, UL_USF));
	run(0.1);
	assert(releases == 1 && requests == 1);
	assert(gre()->dl_tbf_dl_ass_fsm.fi->state == GPRS_RLCMAC_TBF_DL_ASS_ST_IDLE);
	run(0.3);
	assert(!gre()->dl_tbf && requests == 2 && grr == ACCESS);
	assign_uplink();
	assert(data_sent(DATA + 520) && memchr(block, 0x22, block_len));
}

int main(int argc, char **argv) {
	static const struct log_info_cat cats[] = {{.name = "DRLCMAC", .enabled = 1, .loglevel = LOGL_FATAL}};
	static const struct log_info logs = {.cat = cats, .num_cat = 1};
	static const struct {
		const char *name;
		void (*run)(void);
	} tests[] = {
#define T(name) {#name, name}
		T(unanswered), T(window), T(reassigned), T(tbf_est), T(t3164), T(both_directions), T(downlink_gone), T(downlink_answered), T(t3166), T(n3104), T(four_times),
		T(other_tlli), T(no_slot), T(early_ack), T(endless), T(other_tfi), T(codel), T(countdown_queue), T(order), T(leave),
	};

	assert(argc == 2);
	osmo_clock_override_enable(CLOCK_MONOTONIC, true);
	*osmo_clock_override_gettimespec(CLOCK_MONOTONIC) = (struct timespec){.tv_sec = 1000};
	osmo_gettimeofday_override = true;
	osmo_gettimeofday_override_time = (struct timeval){.tv_sec = 1000};
	osmo_init_logging2(talloc_named_const(NULL, 1, "test_packet_retry"), &logs);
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
