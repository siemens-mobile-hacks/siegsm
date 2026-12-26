/* SPDX-License-Identifier: MIT */
/* The carriers, timeslots and start of a packet assignment on their way to layer 1. The frequency
 * parameters go through a PACKET DOWNLINK ASSIGNMENT as it is coded on the air. */
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/mobile/vty.h>
#include <osmocom/bb/modem/vty.h>
#define APN_NODE (VBS_NODE + 1)
int modem_vty_apn_init(void);
#include "l23_gprs.c"

#include <assert.h>
#include <osmocom/core/application.h>
#include <osmocom/core/bitvec.h>
#include <osmocom/core/talloc.h>
#include <osmocom/gprs/rlcmac/rlcmac.h>
#include <osmocom/gprs/rlcmac/types.h>

struct llist_head ms_list;
void *l23_ctx;
const struct l23_app_info l23_app_info;

void gsm_l1_pdch_quality(struct gsm_l1_pdch_quality *q) { memset(q, 0, sizeof(*q)); }
void gsm322_packet_access_failed(struct osmocom_ms *phone) { (void)phone; }

static struct osmo_l1ctl_packet_assignment sent;
static unsigned messages;
static uint32_t param_start;
static int answer;

/* What the bridge gets: the parameter request, and the extra structure behind it. */
static int sink(void *data, const uint8_t *msg, size_t len) {
	const size_t fixed = sizeof(struct l1ctl_hdr) + sizeof(struct l1ctl_info_ul) + sizeof(struct l1ctl_par_req);
	const struct l1ctl_par_req *req = (const void *)(msg + fixed - sizeof(*req));

	(void)data;
	assert(((const struct l1ctl_hdr *)msg)->msg_type == L1CTL_PARAM_REQ);
	assert(req->ta == INPROC_TA_KEEP && req->tx_power == INPROC_POWER_KEEP);
	messages++;
	if (len == fixed + sizeof(param_start)) {
		memcpy(&param_start, msg + fixed, sizeof(param_start));
		return 0;
	}
	assert(len == fixed + sizeof(sent));
	memcpy(&sent, msg + fixed, sizeof(sent));
	return answer;
}

static struct osmocom_ms ms;

/* The cell allocation: ten channels from 20 on, in steps of three. */
static void cell_channels(bool arfcn_0) {
	memset(ms.cellsel.sel_si.freq, 0, sizeof(ms.cellsel.sel_si.freq));
	for (unsigned i = 0; i < 10; i++)
		ms.cellsel.sel_si.freq[20 + 3 * i].mask = 1;
	ms.cellsel.sel_si.freq[0].mask = arfcn_0;
	ms.cellsel.sel_si.freq[5].mask = 2; /* a neighbour's */
}

static int order(const Frequency_Parameters_t *f) {
	static RlcMacDownlink_t msg;
	Packet_Downlink_Assignment_t *a = &msg.u.Packet_Downlink_Assignment;
	uint8_t data[23];
	struct bitvec v = {.data = data, .data_len = sizeof(data)};

	memset(&msg, 0, sizeof(msg));
	memset(data, 0x2b, sizeof(data));
	msg.PAYLOAD_TYPE = 1;
	msg.u.MESSAGE_TYPE = OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_DOWNLINK_ASSIGNMENT;
	a->ID.UnionType = 1;
	a->TIMESLOT_ALLOCATION = 1;
	a->Exist_Frequency_Parameters = 1;
	a->Frequency_Parameters = *f;
	assert(osmo_gprs_rlcmac_encode_downlink(&v, &msg) == 0);
	memset(&msg, 0, sizeof(msg));
	v.cur_bit = 0;
	assert(osmo_gprs_rlcmac_decode_downlink(&v, &msg) == 0 && a->Exist_Frequency_Parameters);
	memset(&sent, 0xee, sizeof(sent));
	messages = 0;
	return osmo_l23_packet_assignment(5213, 1, true, &a->Frequency_Parameters);
}

static void expect(uint8_t hsn, uint8_t maio, unsigned n, const uint16_t *ma) {
	assert(messages == 1 && sent.start_fn == 5213 && sent.moves && sent.has_carriers && sent.tsc == 6);
	assert(sent.hopping && sent.hsn == hsn && sent.maio == maio && sent.n == n);
	assert(!memcmp(sent.ma, ma, n * sizeof(*ma)));
}
#define EXPECT(hsn, maio, ...)                                                                                 \
	do {                                                                                                   \
		static const uint16_t list[] = {__VA_ARGS__};                                                  \
		expect(hsn, maio, ARRAY_SIZE(list), list);                                                     \
	} while (0)

static void refused(const Frequency_Parameters_t *f) { assert(order(f) == -EINVAL && !messages); }

static Frequency_Parameters_t indirect(uint8_t number) {
	return (Frequency_Parameters_t){.TSC = 6, .UnionType = 1,
	                                .u.Indirect_encoding = {.MAIO = 1, .MA_NUMBER = number}};
}

static Frequency_Parameters_t direct_1(uint8_t bits, uint8_t first, uint8_t second) {
	return (Frequency_Parameters_t){
	        .TSC = 6,
	        .UnionType = 2,
	        .u.Direct_encoding_1 = {.MAIO = 1,
	                                .GPRS_Mobile_Allocation = {.HSN = 33,
	                                                           .u.MA = {.MA_LENGTH = (uint8_t)((bits + 7) / 8),
	                                                                    .MA_BitLength = bits,
	                                                                    .MA_BITMAP = {first, second}}}}};
}

static void test_arfcn(void) {
	Frequency_Parameters_t f = {.TSC = 6, .u.ARFCN = 610};

	assert(order(&f) == 0 && messages == 1);
	assert(!sent.hopping && sent.tsc == 6 && sent.n == 1 && sent.ma[0] == 610 && sent.start_fn == 5213);
	ms.cellsel.sel_arfcn = 600 | ARFCN_PCS;
	assert(order(&f) == 0 && sent.ma[0] == (610 | ARFCN_PCS));
	ms.cellsel.sel_arfcn = 20;
	answer = -EBUSY;
	assert(order(&f) == -EBUSY);
	answer = 0;
}

static void test_direct_1(void) {
	/* The last bit is the lowest channel; ten bits come right-aligned in two octets. */
	Frequency_Parameters_t f = direct_1(10, 0x02, 0x05);

	assert(order(&f) == 0);
	EXPECT(33, 1, 20, 26, 47);
	f.u.Direct_encoding_1.MAIO = 3;
	refused(&f);
	f = direct_1(8, 0, 0);
	refused(&f);

	/* The indexes that are removed */
	f = direct_1(8, 0, 0);
	f.u.Direct_encoding_1.GPRS_Mobile_Allocation.UnionType = 1;
	f.u.Direct_encoding_1.GPRS_Mobile_Allocation.u.ARFCN_index_list =
	        (ARFCN_index_list_t){.ElementsOf_ARFCN_INDEX = 7, .ARFCN_INDEX = {0, 1, 2, 4, 5, 6, 7}};
	assert(order(&f) == 0);
	EXPECT(33, 1, 29, 44, 47);
	f.u.Direct_encoding_1.GPRS_Mobile_Allocation.u.ARFCN_index_list.ARFCN_INDEX[3] = 10;
	refused(&f);
	f = direct_1(10, 0x02, 0x05);
	f.u.Direct_encoding_1.GPRS_Mobile_Allocation.ElementsOf_RFL_NUMBER = 1;
	refused(&f);
}

static void test_direct_2(void) {
	/* A variable bit map: from 100 on, 100, 101 and 108. */
	Frequency_Parameters_t f = {
	        .TSC = 6,
	        .UnionType = 3,
	        .u.Direct_encoding_2 = {.MAIO = 2, .HSN = 7, .Length_of_MA_Frequency_List = 5,
	                                .MA_Frequency_List = {0x8e, 0x32, 0x40, 0x80, 0}}};

	assert(order(&f) == 0);
	EXPECT(7, 2, 100, 101, 108);
	f = indirect(15);
	assert(order(&f) == 0);
	EXPECT(7, 1, 100, 101, 108);
	/* From 1022 on, over the end: 1022, 0 and 1. */
	f = (Frequency_Parameters_t){.TSC = 6,
	                             .UnionType = 3,
	                             .u.Direct_encoding_2 = {.MAIO = 2, .HSN = 7, .Length_of_MA_Frequency_List = 5,
	                                                     .MA_Frequency_List = {0x8f, 0xff, 0x30, 0, 0}}};
	assert(order(&f) == 0);
	EXPECT(7, 2, 0, 1, 1022);
	f = indirect(15);
	assert(order(&f) == 0);
	EXPECT(7, 1, 0, 1, 1022);
}

/* TS 44.018 10.5.2.21, TS 44.060 12.10a: ARFCN 0 is the cell allocation's last channel, here the eleventh.
 * TS 45.002 6.2.3: the hopping list begins with the lowest ARFCN, 0 too. */
static void test_arfcn_0(void) {
	static const uint8_t alloc[2] = {0x04, 0x02};
	Frequency_Parameters_t f = direct_1(11, 0x04, 0x02);

	cell_channels(true);
	assert(order(&f) == 0);
	EXPECT(33, 1, 0, 23);
	f = direct_1(8, 0, 0);
	f.u.Direct_encoding_1.GPRS_Mobile_Allocation.UnionType = 1;
	f.u.Direct_encoding_1.GPRS_Mobile_Allocation.u.ARFCN_index_list =
	        (ARFCN_index_list_t){.ElementsOf_ARFCN_INDEX = 8, .ARFCN_INDEX = {0, 1, 2, 3, 4, 5, 6, 7}};
	assert(order(&f) == 0);
	EXPECT(33, 1, 0, 44, 47);
	f.u.Direct_encoding_1.GPRS_Mobile_Allocation.u.ARFCN_index_list =
	        (ARFCN_index_list_t){.ElementsOf_ARFCN_INDEX = 8, .ARFCN_INDEX = {10, 1, 2, 3, 4, 5, 6, 7}};
	assert(order(&f) == 0);
	EXPECT(33, 1, 20, 44, 47);
	osmo_l23_packet_first_carriers(12, alloc, 2);
	f = indirect(15);
	assert(order(&f) == 0);
	EXPECT(12, 1, 0, 23);
	g_rlcmac_ctx->si13_available = true;
	g_rlcmac_ctx->si13ro.Exist_MA = 1;
	g_rlcmac_ctx->si13ro.GPRS_Mobile_Allocation = direct_1(11, 0x04, 0x02).u.Direct_encoding_1.GPRS_Mobile_Allocation;
	f = indirect(14);
	assert(order(&f) == 0);
	EXPECT(33, 1, 0, 23);
	cell_channels(false);
	memset(&g_rlcmac_ctx->si13ro, 0, sizeof(g_rlcmac_ctx->si13ro));
	g_rlcmac_ctx->si13_available = false;
	osmo_l23_packet_first_carriers(0, NULL, 0);
}

static void test_indirect(void) {
	static const uint8_t alloc[2] = {0x02, 0x01};
	Frequency_Parameters_t f = indirect(15), last;

	/* The IMMEDIATE ASSIGNMENT's: channels 1 and 10 */
	osmo_l23_packet_first_carriers(12, alloc, 2);
	assert(order(&f) == 0);
	EXPECT(12, 1, 20, 47);
	/* then the last one that listed channels, */
	last = direct_1(8, 0x06, 0);
	assert(order(&last) == 0);
	assert(order(&f) == 0);
	EXPECT(33, 1, 23, 26);
	/* until the next IMMEDIATE ASSIGNMENT: this one didn't hop. */
	osmo_l23_packet_first_carriers(0, NULL, 0);
	refused(&f);

	for (uint8_t number = 0; number < 14; number++) {
		f = indirect(number);
		refused(&f);
	}
	f = indirect(14);
	refused(&f); /* without an SI13 */
	g_rlcmac_ctx->si13_available = true;
	refused(&f); /* with one that has none */
	g_rlcmac_ctx->si13ro.Exist_MA = 1;
	g_rlcmac_ctx->si13ro.SI13_CHANGE_MARK = 2;
	g_rlcmac_ctx->si13ro.GPRS_Mobile_Allocation = direct_1(8, 0x81, 0).u.Direct_encoding_1.GPRS_Mobile_Allocation;
	assert(order(&f) == 0);
	EXPECT(33, 1, 20, 41);
	f.u.Indirect_encoding.Exist_CHANGE_MARK = 1;
	f.u.Indirect_encoding.CHANGE_MARK.CHANGE_MARK_1 = 1;
	refused(&f);
	f.u.Indirect_encoding.CHANGE_MARK.Exist_CHANGE_MARK_2 = 1;
	f.u.Indirect_encoding.CHANGE_MARK.CHANGE_MARK_2 = 2;
	assert(order(&f) == 0);
	EXPECT(33, 1, 20, 41);
}

static void test_slots(void) {
	messages = 0;
	assert(osmo_l23_packet_assignment(77, 0x81, false, NULL) == -ENOTSUP && !messages);
	assert(osmo_l23_packet_assignment(77, 0x20, false, NULL) == 0 && messages == 1);
	assert(sent.start_fn == 77 && !sent.moves && !sent.has_carriers);
	osmo_l23_packet_param_start(4711);
	assert(messages == 2 && param_start == 4711);
}

int main(void) {
	extern const struct log_info log_info;

	osmo_init_logging2(talloc_named_const(NULL, 1, "carriers"), &log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	assert(osmo_gprs_rlcmac_init(OSMO_GPRS_RLCMAC_LOCATION_MS) == 0);
	osmo_l1ctl_inproc_set_sink(sink, NULL);
	assert(osmo_l23_packet_assignment(77, 0x20, true, NULL) == -ENOTCONN);
	gprs_ms = &ms;
	ms.cellsel.sel_arfcn = 20;
	cell_channels(false);
	test_arfcn();
	test_direct_1();
	test_direct_2();
	test_arfcn_0();
	test_indirect();
	test_slots();
	return 0;
}
