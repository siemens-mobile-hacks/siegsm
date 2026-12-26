/* SPDX-License-Identifier: MIT */
/*
 * A packet assignment that changes the channel at its starting time, from the message on the air to the
 * bursts: RLC/MAC, the port's hooks, the L1CTL transport, the bridge (src/l1.c) and layer 1's packet
 * channel (l1_pdch.c) are the real ones, a frame at a time. The network, the DSP and the packet radio
 * resource FSM are fakes. The parts have tests of their own: test_packet_order.c, test_packet_carriers.c,
 * test_l1_bridge.c and test_l1_pdch_switch.c.
 */
#include <assert.h>
#include "../../../src/l1.c"

#include <osmocom/bb/common/l1ctl.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/timer_compat.h>
#include <osmocom/gprs/rlcmac/csn1_defs.h>
#include <osmocom/gprs/rlcmac/gre.h>
#include <osmocom/gprs/rlcmac/rlc_window_dl.h>
#include <osmocom/gprs/rlcmac/rlcmac_dec.h>
#include <osmocom/gprs/rlcmac/rlcmac_prim.h>
#include <osmocom/gprs/rlcmac/rlcmac_private.h>
#include <osmocom/gprs/rlcmac/tbf_dl.h>
#include <osmocom/gprs/rlcmac/tbf_ul.h>

#include "packet_change.h"

#define OUR_TLLI   0x782f1988u
#define CCCH       6381u
#define OTHERS_USF 6u

static const struct air_channel old_channel = {.tn = 7, .tsc = 5, .n = 1, .arfcn = {33}};
static const uint8_t old_tfi = 9, old_usf = 2, new_tfi = 12, new_usf = 5;

static struct osmocom_ms *ms;
static struct gsm_l1_msg orders[16];
static unsigned orders_n;
static uint32_t now_fn;

void l1_pdch_apply(const struct gsm_l1_msg *m); /* l1_internal.h */

/* ---- layer 1's side of the bridge ---- */

/* A request takes effect at the next frame. */
int gsm_l1_request(const struct gsm_l1_msg *req) {
	assert(orders_n < ARRAY_SIZE(orders));
	orders[orders_n++] = *req;
	return 0;
}

bool gsm_l1_camped(struct gsm_l1_channel *cell, uint8_t *bsic, uint32_t *fn, int16_t *freq_err) {
	(void)bsic;
	(void)freq_err;
	*cell = (struct gsm_l1_channel){.arfcn = 30};
	if (fn)
		*fn = now_fn;
	return true;
}
bool gsm_l1_pm_channel(const struct gsm_l1_channel *c) { (void)c; abort(); }
void gsm_l1_pdch_trace(struct gsm_l1_pdch_trace *out) { memset(out, 0, sizeof(*out)); }
int gsm_l1_sim(const uint8_t *apdu, size_t len, uint8_t *resp, size_t max) {
	(void)apdu;
	(void)len;
	(void)resp;
	(void)max;
	abort();
}
void gsm_l1_tch_trace(struct gsm_l1_tch_trace *out) { (void)out; abort(); }
void cbch_resync(void) {}
void cbch_si3(const uint8_t block[23]) { (void)block; }
bool cbch_si4(const uint8_t block[23], uint16_t arfcn, uint8_t *tsc) { (void)block; (void)arfcn; (void)tsc; return false; }
int cbch_block(uint32_t fn, bool good, const uint8_t block[23]) { (void)fn; (void)good; (void)block; return -1; }
bool sim_take_pin_lost(void) { return false; }
void osmo_l23_sim_pin_lost(void) {}
void toolkit_look(void) {}
void siegsm_event_pin_result(enum siegsm_pin_result result, uint8_t tries) { (void)result; (void)tries; }
void siegsm_event_puk_result(enum siegsm_pin_result result, uint8_t tries) { (void)result; (void)tries; }
void siegsm_event_code_result(enum l23_sim_code code, enum siegsm_pin_result result, uint8_t tries) {
	(void)code;
	(void)result;
	(void)tries;
}

/* ---- layer23's side ---- */

int __wrap_osmo_l1ctl_inproc_rx(const uint8_t *msg, size_t len);
int __wrap_osmo_l1ctl_inproc_rx(const uint8_t *msg, size_t len) {
	const void *p = msg + sizeof(struct l1ctl_hdr);

	if (msg[0] == L1CTL_GPRS_RTS_IND) {
		const struct l1ctl_gprs_rts_ind *r = p;

		osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(r->tn, ntohl(r->fn), r->usf));
	} else if (msg[0] == L1CTL_GPRS_DL_BLOCK_IND) {
		const struct l1ctl_gprs_dl_block_ind *d = p;
		const size_t data = len - sizeof(struct l1ctl_hdr) - sizeof(*d);
		uint8_t block[GSM_L1_PDCH_MAX];

		memcpy(block, d->data, data);
		osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(
		        d->hdr.tn, ntohl(d->hdr.fn), d->meas.rx_lev, ntohs(d->meas.ber10k), (int16_t)ntohs(d->meas.ci_cb),
		        block, (uint8_t)data));
	} else if (msg[0] == L1CTL_GPRS_UL_BLOCK_CNF) {
		const struct l1ctl_gprs_ul_block_cnf *c = p;
		const size_t data = len - sizeof(struct l1ctl_hdr) - sizeof(*c);
		uint8_t block[GSM_L1_PDCH_MAX];

		memcpy(block, c->data, data);
		osmo_gprs_rlcmac_prim_lower_up(
		        osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_cnf(c->tn, ntohl(c->fn), block, (uint8_t)data));
	} else {
		abort();
	}
	return 0;
}

static int sink(void *data, const uint8_t *msg, size_t len) {
	(void)data;
	return request(msg, len);
}

static int up(struct osmo_gprs_rlcmac_prim *p, void *data) {
	(void)p;
	(void)data;
	return 0;
}

/* As the packet radio resource FSM passes them on (modem/grr.c). */
static int down(struct osmo_gprs_rlcmac_prim *p, void *data) {
	const struct osmo_gprs_rlcmac_l1ctl_prim *q = &p->l1ctl;

	(void)data;
	switch (p->oph.primitive) {
	case OSMO_GPRS_RLCMAC_L1CTL_PDCH_ESTABLISH:
		osmo_l1ctl_inproc_pdch_param(ms, q->pdch_est_req.ta, 5);
		return l1ctl_tx_dm_est_req_h0(ms, q->pdch_est_req.arfcn, RSL_CHAN_OSMO_PDCH | q->pdch_est_req.ts_nr,
		                              q->pdch_est_req.tsc, GSM48_CMODE_SIGN, 0, 0);
	case OSMO_GPRS_RLCMAC_L1CTL_PDCH_DATA:
		return l1ctl_tx_gprs_ul_block_req(ms, q->pdch_data_req.fn, q->pdch_data_req.ts_nr, q->pdch_data_req.data,
		                                  q->pdch_data_req.data_len);
	case OSMO_GPRS_RLCMAC_L1CTL_CFG_UL_TBF:
		return osmo_l1ctl_inproc_ul_tbf(ms, q->cfg_ul_tbf_req.ul_tbf_nr, q->cfg_ul_tbf_req.ul_slotmask,
		                                q->cfg_ul_tbf_req.start_fn, q->cfg_ul_tbf_req.ul_usf);
	case OSMO_GPRS_RLCMAC_L1CTL_CFG_DL_TBF:
		return l1ctl_tx_gprs_dl_tbf_cfg_req(ms, q->cfg_dl_tbf_req.dl_tbf_nr, q->cfg_dl_tbf_req.dl_slotmask,
		                                    q->cfg_dl_tbf_req.start_fn, q->cfg_dl_tbf_req.dl_tfi);
	case OSMO_GPRS_RLCMAC_L1CTL_RACH:
		return 0;
	default:
		abort(); /* nothing releases the channel */
	}
}

static struct gprs_rlcmac_entity *gre(void) {
	return llist_first_entry(&g_rlcmac_ctx->gre_list, struct gprs_rlcmac_entity, entry);
}

static void run_to(uint32_t fn) {
	while (now_fn < fn) {
		struct gsm_l1_msg m;

		for (unsigned i = 0; i < orders_n; i++)
			l1_pdch_apply(&orders[i]);
		orders_n = 0;
		now_fn = air_frame();
		while (air_indication(&m))
			on_ind(NULL, &m);
		const double now = (now_fn - CCCH) * 0.12 / 26;
		osmo_gettimeofday_override_time = (struct timeval){1000 + (long)now, (long)((now - (long)now) * 1e6)};
		*osmo_clock_override_gettimespec(CLOCK_MONOTONIC) =
		        (struct timespec){1000 + (long)now, (long)((now - (long)now) * 1e9)};
		osmo_timers_prepare();
		osmo_timers_update();
	}
}

/* ---- the network ---- */

static uint32_t next_block(uint32_t fn) {
	do
		fn++;
	while (fn % 13 != 0 && fn % 13 != 4 && fn % 13 != 8);
	return fn;
}

/* Blocks with nothing for the phone but the USF, in [from, to), except at skip. */
static void idle_blocks(const struct air_channel *c, uint32_t from, uint32_t to, uint8_t usf, uint32_t skip) {
	uint8_t block[23];

	memset(block, 0x2b, sizeof(block));
	block[0] = 0x40 | usf;
	block[1] = OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_DOWNLINK_DUMMY_CONTROL_BLOCK << 2;
	for (uint32_t fn = from; fn < to; fn = next_block(fn))
		if (fn != skip)
			air_send(c, fn, block);
}

static void message(const struct air_channel *c, uint32_t fn, RlcMacDownlink_t *msg, uint8_t type, uint8_t usf) {
	uint8_t data[23];
	struct bitvec v = {.data = data, .data_len = sizeof(data)};

	memset(data, 0x2b, sizeof(data));
	msg->PAYLOAD_TYPE = 1;
	msg->USF = usf;
	msg->u.MESSAGE_TYPE = type;
	assert(osmo_gprs_rlcmac_encode_downlink(&v, msg) == 0);
	air_send(c, fn, data);
}

static Starting_Frame_Number_t at(uint32_t fn) {
	Starting_Frame_Number_t s = {.UnionType = 0};

	s.u.StartingTime.N32 = fn / 1326 % 32;
	s.u.StartingTime.N51 = fn % 51;
	s.u.StartingTime.N26 = fn % 26;
	return s;
}

static Frequency_Parameters_t carriers(const struct air_channel *c) {
	Frequency_Parameters_t f = {.TSC = c->tsc, .u.ARFCN = c->arfcn[0]};

	if (c->n == 1)
		return f;
	/* A variable bit map from the lowest channel on. */
	f = (Frequency_Parameters_t){.TSC = c->tsc, .UnionType = 3, .u.Direct_encoding_2 = {.MAIO = c->maio}};
	f.u.Direct_encoding_2.Length_of_MA_Frequency_List = 6;
	uint8_t *list = f.u.Direct_encoding_2.MA_Frequency_List;
	list[0] = 0x8e | c->arfcn[0] >> 9;
	list[1] = (uint8_t)(c->arfcn[0] >> 1);
	list[2] = (uint8_t)(c->arfcn[0] << 7);
	for (unsigned i = 1; i < c->n; i++) {
		unsigned bit = c->arfcn[i] - c->arfcn[0];

		list[2 + bit / 8] |= 0x80 >> bit % 8;
	}
	return f;
}

/* A long uplink TBF runs on the old channel. Returns the first block after its acknowledgement. */
static uint32_t transfer(void) {
	/* Timeslot 7, TSC 5, ARFCN 33; HH: an uplink TBF, TFI 9, dynamic allocation, USF 2, CS-1 */
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x10, 0x0f, 0xa0, 33, 0x78, 0x25, 0xa0, 33, 0x00};
	uint8_t llc[1500] = {0x01, 0xc0};
	struct osmo_gprs_rlcmac_prim *p = osmo_gprs_rlcmac_prim_alloc_grr_unitdata_req(OUR_TLLI, llc, sizeof(llc));
	RlcMacDownlink_t ack = {0};
	Ack_Nack_Description_t *d = &ack.u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct.Ack_Nack_Description;
	const uint32_t rest = 0xCu << 28 | 1u << 27 | (uint32_t)old_tfi << 22 | 0u << 20 | (uint32_t)old_usf << 17;
	const uint32_t first = 6448;

	air_start(CCCH);
	now_fn = CCCH;
	p->grr.unitdata_req.sapi = OSMO_GPRS_RLCMAC_LLC_SAPI_SNDCP3;
	p->grr.unitdata_req.radio_prio = 1;
	assert(osmo_gprs_rlcmac_prim_upper_down(p) == 0);
	memset(ia + 12, 0x2b, sizeof(ia) - 12);
	/* Unlike the padding, the octets are as they are: 0x2b's bits are the L of L|H. */
	ia[12] = (uint8_t)(rest >> 24);
	ia[13] = (uint8_t)(rest >> 16);
	ia[14] = 0;
	ia[15] = 0;
	osmo_gprs_rlcmac_prim_lower_up(osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(CCCH, ia));
	assert(gre()->ul_tbf && gre()->ul_tbf->cur_alloc.ul_tfi == old_tfi);

	const uint32_t acked = first + 39;
	idle_blocks(&old_channel, CCCH - CCCH % 13, acked, old_usf, UINT32_MAX);
	ack.u.Packet_Uplink_Ack_Nack.UPLINK_TFI = old_tfi;
	ack.u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct.Common_Uplink_Ack_Nack_Data.Exist_CONTENTION_RESOLUTION_TLLI = 1;
	ack.u.Packet_Uplink_Ack_Nack.u.PU_AckNack_GPRS_Struct.Common_Uplink_Ack_Nack_Data.CONTENTION_RESOLUTION_TLLI = OUR_TLLI;
	d->STARTING_SEQUENCE_NUMBER = 1;
	memset(d->RECEIVED_BLOCK_BITMAP, 0xff, sizeof(d->RECEIVED_BLOCK_BITMAP));
	message(&old_channel, acked, &ack, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ACK_NACK, old_usf);
	return next_block(acked);
}

static bool is_ack(const struct air_block *b) {
	return b->len == 23 && b->block[0] >> 6 == 1 &&
	       b->block[1] >> 2 == OSMO_GPRS_RLCMAC_UL_MSGT_PACKET_CONTROL_ACK;
}

/* What went out: the old channel's blocks before the start, the new one's from there on, the poll's
 * answer in its block, and the data blocks in order. Layer 1 leaves a timeslot some frames early (l1_pdch.c),
 * which costs the block it already has; RLC repeats that one. */
static void check_uplink(const struct air_channel *to, uint32_t polled, uint32_t start, uint8_t tfi) {
	unsigned before = 0, after = 0, acks = 0, bsn = 0;
	uint32_t last_old = 0, first_new = 0;

	for (unsigned i = 0; i < air_sent_n; i++) {
		const struct air_block *b = &air_sent[i];
		const bool moved = b->fn >= start;

		assert(b->channel == (moved ? to : &old_channel));
		if (is_ack(b)) {
			assert(b->fn == polled);
			acks++;
			continue;
		}
		if (b->block[0] >> 6)
			continue;
		assert((b->block[1] >> 1 & 31) == (moved ? tfi : old_tfi));
		if (moved && !after++) {
			first_new = b->fn;
			bsn += to->tn != old_channel.tn;
		}
		assert(b->block[2] >> 1 == (int)bsn++);
		if (!moved && ++before)
			last_old = b->fn;
	}
	assert(acks == 1 && before > 5 && after > 5);
	/* No more than a few blocks are lost to the change. */
	assert(start - last_old <= 26 && first_new - start <= 30);
}

/* PACKET UPLINK ASSIGNMENT, polled, with another USF and TFI and the carriers from start on. Others use
 * both channels at the wrong times. */
static void uplink_moves(const struct air_channel *to) {
	const uint32_t msg = transfer() + 13, start = msg - msg % 13 + 65;
	RlcMacDownlink_t m = {.SP = 1};
	PUA_GPRS_t *g = &m.u.Packet_Uplink_Assignment.u.PUA_GPRS_Struct;
	Dynamic_Allocation_t *da = &g->u.Dynamic_Allocation;

	air_channels(&old_channel, to);
	idle_blocks(&old_channel, msg - 13, start, old_usf, msg);
	idle_blocks(to, msg, start, to->tn == old_channel.tn ? OTHERS_USF : new_usf, UINT32_MAX);
	idle_blocks(&old_channel, start, start + 200, old_usf, UINT32_MAX);
	idle_blocks(to, start, start + 200, new_usf, UINT32_MAX);

	m.u.Packet_Uplink_Assignment.ID.u.Global_TFI.u.UPLINK_TFI = old_tfi;
	g->UnionType = 1;
	g->Exist_Frequency_Parameters = 1;
	g->Frequency_Parameters = carriers(to);
	da->Exist_UPLINK_TFI_ASSIGNMENT = 1;
	da->UPLINK_TFI_ASSIGNMENT = new_tfi;
	da->Exist_TBF_Starting_Time = 1;
	da->TBF_Starting_Time = at(start);
	da->u.Timeslot_Allocation[to->tn].Exist = 1;
	da->u.Timeslot_Allocation[to->tn].USF_TN = new_usf;
	message(&old_channel, msg, &m, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_UPLINK_ASSIGNMENT, old_usf);

	run_to(start + 100); /* before the window of 64 blocks is full */
	check_uplink(to, msg + 13, start, new_tfi);
}

int main(int argc, char **argv) {
	static const struct air_channel slot = {.tn = 2, .tsc = 3, .n = 1, .arfcn = {77}},
	                                carrier = {.tn = 7, .tsc = 3, .n = 1, .arfcn = {77}},
	                                hopping = {.tn = 7, .tsc = 5, .maio = 1, .n = 3, .arfcn = {0, 5, 21}},
	                                both = {.tn = 4, .tsc = 1, .maio = 2, .n = 4, .arfcn = {0, 1, 9, 30}};
	static const struct {
		const char *name;
		const struct air_channel *to;
	} cases[] = {{"slot", &slot}, {"carrier", &carrier}, {"hopping", &hopping}, {"both", &both}};
	static const struct log_info_cat cats[] = {{.name = "DRLCMAC", .enabled = 1, .loglevel = LOGL_FATAL}};
	static const struct log_info logs = {.cat = cats, .num_cat = 1};

	assert(argc == 2);
	radio_up = true;
	ms = packet_change_port();
	osmo_clock_override_enable(CLOCK_MONOTONIC, true);
	*osmo_clock_override_gettimespec(CLOCK_MONOTONIC) = (struct timespec){.tv_sec = 1000};
	osmo_gettimeofday_override = true;
	osmo_gettimeofday_override_time = (struct timeval){.tv_sec = 1000};
	osmo_init_logging2(talloc_named_const(NULL, 1, "test_packet_change"), &logs);
	for (int c = OSMO_GPRS_RLCMAC_LOGC_RLCMAC; c <= OSMO_GPRS_RLCMAC_LOGC_TBFDL; c++)
		osmo_gprs_rlcmac_set_log_cat(c, 0);
	assert(!osmo_gprs_rlcmac_init(OSMO_GPRS_RLCMAC_LOCATION_MS));
	osmo_gprs_rlcmac_prim_set_up_cb(up, NULL);
	osmo_gprs_rlcmac_prim_set_down_cb(down, NULL);
	osmo_l1ctl_inproc_set_sink(sink, NULL);
	assert(!osmo_gprs_rlcmac_prim_upper_down(osmo_gprs_rlcmac_prim_alloc_gmmrr_assign_req(0xffffffffu, OUR_TLLI)));
	for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
		if (strcmp(cases[i].name, argv[1]))
			continue;
		air_channels(&old_channel, cases[i].to);
		uplink_moves(cases[i].to);
		return 0;
	}
	return 2;
}
