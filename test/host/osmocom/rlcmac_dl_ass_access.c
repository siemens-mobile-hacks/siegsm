/* SPDX-License-Identifier: MIT */
/*
 * A downlink TBF assigned on the CCCH while the MS's own packet access is in progress
 * (patches/rlcmac-dl-ass-aborts-access.patch, TS 44.018 3.5.2.1.2), on libosmo-gprs's RLC/MAC as
 * FW89 patches it, independent of any timing:
 *   1. data for the uplink: RLC/MAC asks for a RACH (the packet access starts);
 *   2. before any IMMEDIATE ASSIGNMENT for that access, one for a downlink TBF to the MS's TLLI
 *      (the emulator's cell sends it so at the re-camp after a call);
 *   3. a downlink data block on that TBF, final and polled;
 *   4. the poll's request to transmit: the answer must be a PACKET DOWNLINK ACK/NACK with a
 *      Channel Request Description, the uplink TBF asked for as in packet transfer mode.
 * Before the patch the access's UL TBF stayed waiting for its CCCH assignment, the ACK/NACK
 * asked for nothing, and the MS sat on the PDCH for ever.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>
#include <osmocom/core/timer.h>
#include <osmocom/gprs/rlcmac/csn1_defs.h>
#include <osmocom/gprs/rlcmac/rlcmac.h>
#include <osmocom/gprs/rlcmac/rlcmac_dec.h>
#include <osmocom/gprs/rlcmac/rlcmac_prim.h>
#include <osmocom/gprs/rlcmac/types.h>

#define TLLI    0x782f1988u /* the emulator's test identity's */
#define TS      7u
#define DL_FN   4u
#define POLL_FN 17u /* RRBP 0: N + 13 */

/* The emulator's cell's assignment (its GSMTAP copy): PDTCH on TS 7, TSC 0, the TLLI above. */
static const uint8_t ia_dl_tbf[23] = {0x2d, 0x06, 0x3f, 0x30, 0x0f, 0x02, 0x00, 0x7d, 0x9a, 0x88,
        0x00, 0x00, 0xd7, 0x82, 0xf1, 0x98, 0x89, 0x40, 0x23, 0x2b, 0x2b, 0x2b, 0x2b};

/* An LLC UI frame's start: what goes up is not looked at. */
static const uint8_t llc_frame[] = {0x01, 0xc0, 0x00, 0x08, 0x01, 0x01, 0xd5, 0x71, 0x00, 0x00};

static unsigned int rach_reqs, pdch_ests, releases, pages;
static bool circuit_busy;

bool osmo_l23_packet_page(const Packet_Paging_Request_t *req) {
	OSMO_ASSERT(req->Count_Repeated_Page_info == 1);
	pages++;
	return circuit_busy;
}

bool osmo_l23_packet_access_blocked(void) {
	return circuit_busy;
}
static int dl_tfi = -1;
static uint8_t ul_block[23];
static bool ul_block_seen;
static uint32_t sba_fn = 6391;
static bool no_usf;

static int up_cb(struct osmo_gprs_rlcmac_prim *prim, void *user_data) {
	(void)prim;
	(void)user_data;
	return 0;
}

static int down_cb(struct osmo_gprs_rlcmac_prim *prim, void *user_data) {
	(void)user_data;
	if (prim->oph.sap != OSMO_GPRS_RLCMAC_SAP_L1CTL)
		return 0;
	switch (OSMO_PRIM_HDR(&prim->oph)) {
		case OSMO_PRIM(OSMO_GPRS_RLCMAC_L1CTL_RACH, PRIM_OP_REQUEST):
			rach_reqs++;
			break;
		case OSMO_PRIM(OSMO_GPRS_RLCMAC_L1CTL_PDCH_RELEASE, PRIM_OP_REQUEST):
			releases++;
			break;
		case OSMO_PRIM(OSMO_GPRS_RLCMAC_L1CTL_PDCH_ESTABLISH, PRIM_OP_REQUEST):
			pdch_ests++;
			break;
		case OSMO_PRIM(OSMO_GPRS_RLCMAC_L1CTL_CFG_UL_TBF, PRIM_OP_REQUEST):
			if (prim->l1ctl.cfg_ul_tbf_req.ul_slotmask == (1u << TS))
				no_usf = prim->l1ctl.cfg_ul_tbf_req.ul_usf[TS] == 0xff;
			break;
		case OSMO_PRIM(OSMO_GPRS_RLCMAC_L1CTL_CFG_DL_TBF, PRIM_OP_REQUEST):
			if (prim->l1ctl.cfg_dl_tbf_req.dl_slotmask)
				dl_tfi = prim->l1ctl.cfg_dl_tbf_req.dl_tfi;
			break;
		case OSMO_PRIM(OSMO_GPRS_RLCMAC_L1CTL_PDCH_DATA, PRIM_OP_REQUEST):
			if ((prim->l1ctl.pdch_data_req.fn == POLL_FN || prim->l1ctl.pdch_data_req.fn == sba_fn) &&
			        prim->l1ctl.pdch_data_req.data_len >= sizeof(ul_block)) {
				memcpy(ul_block, prim->l1ctl.pdch_data_req.data, sizeof(ul_block));
				ul_block_seen = true;
			}
			break;
		default:
			break;
	}
	return 0;
}

static unsigned int bit(const uint8_t *b, unsigned int i) {
	return (b[i / 8] >> (7 - i % 8)) & 1u;
}

static unsigned int bits(const uint8_t *b, unsigned int i, unsigned int n) {
	unsigned int v = 0;

	while (n--)
		v = v << 1 | bit(b, i++);
	return v;
}

static const struct log_info_cat cats[] = {
        [0] = {.name = "DRLCMAC", .enabled = 1, .loglevel = LOGL_NOTICE},
};
static const struct log_info log_info = {.cat = cats, .num_cat = ARRAY_SIZE(cats)};

static void boundary(void) {
	StartingTime_t target = {0};
	OSMO_ASSERT(TBF_StartingTime_to_fn(&target, 10608) == 10608);
	OSMO_ASSERT(TBF_StartingTime_to_fn(&target, 10609) == 42432);
	OSMO_ASSERT(TBF_StartingTime_to_fn(&target, 42432) == 42432);
	OSMO_ASSERT(TBF_StartingTime_to_fn(&target, 42433) == 42433);
}

/* Two-phase CCCH assignment from the S75 emulator, TN7, start FN 6391. */
static void single_block(const char *mode) {
	bool rollover = !strcmp(mode, "cycle") || !strcmp(mode, "wrap");
	bool late = !rollover && strcmp(mode, "exact") != 0;
	uint32_t received = !strcmp(mode, "same") ? 6391 : !strcmp(mode, "past") ? 6392 : 6381;
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x10, 0x0f, 0x02, 0x00, 0x78, 0x25, 0xa0,
	        0x00, 0x00, 0xc0, 0x09, 0x10, 0xab, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b};
	struct osmo_gprs_rlcmac_prim *prim;
	if (rollover) {
		/* Replace the 16-bit absolute start (bit 13 in the rest octets)
		 * with zero. Receive one CCCH block before the RFN/FN rollover. */
		ia[13] &= 0xf8;
		ia[14] = 0;
		ia[15] &= 7;
		received = !strcmp(mode, "cycle") ? 42432 - 35 : 2715648 - 35;
		sba_fn = !strcmp(mode, "cycle") ? 42432 : 0;
	}
	osmo_gettimeofday_override = true;
	prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(received, ia);
	OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
	OSMO_ASSERT(pdch_ests == 1);
	/* No TBF is configured if the reservation was already unusable on CCCH. */
	if (rollover || received < sba_fn) {
		OSMO_ASSERT(no_usf);
		uint32_t previous = rollover ? (sba_fn + 2715648 - 5) % 2715648 : 6387;
		prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(TS, previous, 7);
		OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
		OSMO_ASSERT(!ul_block_seen);
		if (!late) {
			prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(TS, sba_fn, 7);
			OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
			OSMO_ASSERT(ul_block_seen);
		}
		prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(TS, rollover ? sba_fn + 8 : 6400, 7);
		OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
	}
	osmo_gettimeofday_override_add(0, 100000);
	osmo_timers_update();
	OSMO_ASSERT(releases == (late ? 1 : 0));
	OSMO_ASSERT(rach_reqs == 1);
	if (releases) {
		prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_ready_ind();
		OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
	}
	OSMO_ASSERT(rach_reqs == (late ? 2 : 1));
}

/* Our request answered with an uplink assignment for EGPRS, or with a fixed allocation, which the
 * decoder refuses: not followed, and the access goes on, as without an answer. */
static void foreign(bool ends) {
	static const uint8_t rest[][11] = {
	        {0x41, 0xff, 0x4a, 0xec, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b}, /* LH 00: EGPRS */
	        {0x48, 0x11, 0x22, 0x33, 0x44, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b},
	        {0xc8, 0x50, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b}, /* HH 00 1: fixed */
	};
	uint8_t ia[23] = {0x2d, 0x06, 0x3f, 0x10, 0x0f, 0x02, 0x00, 0x78, 0x25, 0xa0};
	struct osmo_gprs_rlcmac_prim *prim;

	osmo_gettimeofday_override = true;
	for (unsigned i = 0; i < 100 * ARRAY_SIZE(rest); i++) {
		memcpy(ia + 12, rest[i % ARRAY_SIZE(rest)], 11);
		prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(6381, ia);
		OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) < 0);
		osmo_gettimeofday_override_add(1, 0);
		osmo_timers_update();
		OSMO_ASSERT(!pdch_ests && !releases && rach_reqs == 1);
	}
	if (!ends) {
		single_block("exact");
		return;
	}
	/* After the access the data that waits asks again, once. */
	prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_ready_ind();
	OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
	OSMO_ASSERT(rach_reqs == 2 && !pdch_ests);
}

int main(int argc, char **argv) {
	void *ctx = talloc_named_const(NULL, 1, "rlcmac_dl_ass_access");
	struct osmo_gprs_rlcmac_prim *prim;
	uint8_t dl[23];
	int failures = 0;

	osmo_init_logging2(ctx, &log_info);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_RLCMAC, 0);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_TBFUL, 0);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_TBFDL, 0);
	OSMO_ASSERT(osmo_gprs_rlcmac_init(OSMO_GPRS_RLCMAC_LOCATION_MS) == 0);
	osmo_gprs_rlcmac_prim_set_up_cb(up_cb, NULL);
	osmo_gprs_rlcmac_prim_set_down_cb(down_cb, NULL);

	prim = osmo_gprs_rlcmac_prim_alloc_gmmrr_assign_req(0xffffffffu /* none yet */, TLLI);
	OSMO_ASSERT(osmo_gprs_rlcmac_prim_upper_down(prim) == 0);

	prim = osmo_gprs_rlcmac_prim_alloc_grr_unitdata_req(
	        TLLI, (uint8_t *)llc_frame, sizeof(llc_frame));
	prim->grr.unitdata_req.sapi = OSMO_GPRS_RLCMAC_LLC_SAPI_SNDCP3;
	prim->grr.unitdata_req.radio_prio = 1;
	OSMO_ASSERT(osmo_gprs_rlcmac_prim_upper_down(prim) == 0);
	if (rach_reqs != 1) {
		printf("FAIL: the uplink data started %u packet accesses, not 1\n", rach_reqs);
		return 1;
	}

	/* Another MS gets a downlink assignment while we await our own.
	 * Stay on CCCH, including for the single-block cases below. */
	memcpy(dl, ia_dl_tbf, sizeof(dl));
	dl[13] ^= 1; /* inside the TLLI */
	prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(0, dl);
	(void)osmo_gprs_rlcmac_prim_lower_up(prim);
	OSMO_ASSERT(pdch_ests == 0 && releases == 0 && dl_tfi == -1 && rach_reqs == 1);

	/* A Mobile Allocation longer than the block: refused before its rest octets are looked for. */
	for (unsigned len = 12; len < 256; len++) {
		memcpy(dl, ia_dl_tbf, sizeof(dl));
		dl[11] = (uint8_t)len;
		prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(0, dl);
		OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == -EINVAL);
		OSMO_ASSERT(pdch_ests == 0 && dl_tfi == -1);
	}

	if (argc == 2 && !strcmp(argv[1], "boundary")) {
		boundary();
		return 0;
	}
	if (argc == 2 && !strncmp(argv[1], "foreign", 7)) {
		foreign(!strcmp(argv[1], "foreign-only"));
		return 0;
	}
	bool drain = argc == 2 && (!strcmp(argv[1], "poll") || !strcmp(argv[1], "watchdog"));
	if (argc == 2 && !drain && strcmp(argv[1], "page")) {
		single_block(argv[1]);
		return 0;
	}
	prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_data_ind(0, (uint8_t *)ia_dl_tbf);
	OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
	if (argc == 2 && !drain) {
		uint8_t wire[23] = {0x47, 0x88, 0x31, 0x47, 0xea, 0xcf, 0x78};
		OSMO_ASSERT(pdch_ests == 1 && dl_tfi >= 0);
		osmo_gettimeofday_override = true;
		for (unsigned i = 0; i < 2; i++) {
			circuit_busy = i != 0;
			prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(
			        TS, 4 + 4 * i, 0, 0, 0, wire, sizeof(wire));
			OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
			OSMO_ASSERT(pages == i + 1);
			osmo_gettimeofday_override_add(0, 100000);
			osmo_timers_update();
			OSMO_ASSERT(releases == i);
		}
		/* Queued data must wait until circuit service returns to idle. */
		for (unsigned i = 0; i < 2; i++) {
			circuit_busy = i == 0;
			prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_ccch_ready_ind();
			OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
			OSMO_ASSERT(rach_reqs == i + 1);
		}
		return 0;
	}
	if (pdch_ests != 1 || dl_tfi < 0) {
		printf("FAIL: the downlink assignment was not taken (PDCH %u, TFI %d)\n", pdch_ests,
		        dl_tfi);
		return 1;
	}

	/* RLC data block, TS 44.060 10.2.1: RRBP 0, S/P 1, USF 7; TFI, FBI 1; BSN 0, E 0; one LLC
	 * frame's last part (LI, M 0, E 1); the rest filler. */
	memset(dl, 0x2b, sizeof(dl));
	dl[0] = 0x0f;
	dl[1] = (uint8_t)(dl_tfi << 1 | 1);
	dl[2] = 0x00;
	dl[3] = (uint8_t)(sizeof(llc_frame) << 2 | 1);
	memcpy(&dl[4], llc_frame, sizeof(llc_frame));
	prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, DL_FN, 0, 0, 0, dl, sizeof(dl));
	OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);

	if (drain) {
		uint8_t wire[23] = {0x47, 0x88, 0x31, 0x47, 0xea, 0xcf, 0x78};
		osmo_gettimeofday_override = true;
		circuit_busy = true;
		prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, 8, 0, 0, 0, wire, sizeof(wire));
		OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
		osmo_gettimeofday_override_add(0, 35000);
		osmo_timers_update();
		OSMO_ASSERT(pages == 1 && !releases);
		if (!strcmp(argv[1], "watchdog")) {
			osmo_gettimeofday_override_add(0, 426000);
			osmo_timers_update();
			OSMO_ASSERT(!releases);
			osmo_gettimeofday_override_add(0, 1000);
			osmo_timers_update();
			osmo_gettimeofday_override_add(0, 30000);
			osmo_timers_update();
			OSMO_ASSERT(releases == 1);
			return 0;
		}
	}
	prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_rts_ind(TS, POLL_FN, 7);
	OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);

	/* PACKET DOWNLINK ACK/NACK, TS 44.060 11.2.6: the control header (8 bits), the message
	 * type (6), the TFI (5), the Ack/Nack Description (1 + 7 + 64), then the Channel Request
	 * Description's presence bit. */
	if (!ul_block_seen) {
		printf("FAIL: nothing sent on the poll\n");
		return 1;
	}
	if (bits(ul_block, 0, 2) != 1 || bits(ul_block, 8, 6) != 0x02) {
		printf("FAIL: the poll's answer is not a PACKET DOWNLINK ACK/NACK (%02x %02x)\n",
		        ul_block[0], ul_block[1]);
		return 1;
	}
	if (bits(ul_block, 14, 5) != (unsigned int)dl_tfi) {
		printf("FAIL: the ACK/NACK names TFI %u, the TBF has %d\n", bits(ul_block, 14, 5), dl_tfi);
		failures++;
	}
	if (drain) {
		OSMO_ASSERT(!bit(ul_block, 91));
		osmo_gettimeofday_override_add(0, 30000);
		osmo_timers_update();
		OSMO_ASSERT(releases == 1);
		return failures;
	}
	if (!bit(ul_block, 91)) {
		printf("FAIL: the ACK/NACK asks for no uplink TBF (no Channel Request Description): the "
		       "packet access the downlink assignment came in was not aborted\n");
		failures++;
	}
	if (rach_reqs != 1) {
		printf("FAIL: %u packet accesses\n", rach_reqs);
		failures++;
	}
	if (failures == 0)
		printf("PASS: the downlink TBF aborted the packet access; its ACK/NACK asks for the uplink "
		       "TBF\n");
	return failures ? 1 : 0;
}
