/* SPDX-License-Identifier: MIT */
/*
 * LLC, SNDCP, GMM, SM, the modem app's glue and the port's retry policy against a scripted network
 * (patches/llc-peer-frames.patch, sndcp-peer-frames.patch, gmm-procedures.patch,
 * sm-procedures.patch, modem-*.patch, common-apn-fsm.patch, port/inproc/l23_gprs_retry.c). RLC/MAC
 * and the TUN are cut off, and the clock is the test's.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <osmocom/bb/common/apn.h>
#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/modem/gmm.h>
#include <osmocom/bb/modem/grr.h>
#include <osmocom/bb/modem/llc.h>
#include <osmocom/bb/modem/modem.h>
#include <osmocom/bb/modem/sm.h>
#include <osmocom/bb/modem/sndcp.h>
#include <osmocom/core/application.h>
#include <osmocom/core/fsm.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/netdev.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/tun.h>
#include <osmocom/gprs/sndcp/sndcp_private.h>
#include <osmocom/gprs/gmm/gmm_private.h>
#include <osmocom/gprs/llc/llc_private.h>
#include <osmocom/gprs/rlcmac/rlcmac_prim.h>
#include <osmocom/gprs/sm/sm_private.h>

#include "l23_gprs_retry.h"

uint32_t gprs_llc_fcs(const uint8_t *data, size_t len);

bool gsm_l1_transmit_on(void) { return true; }

struct llist_head ms_list;
void *l23_ctx;

/* The rest of app_modem.c and ms.c, which the test does not run. */
char l23_cfg[1];
int (*l23_app_start)(void);
int (*l23_app_exit)(void);
struct osmo_fsm grr_fsm_def;
int modem_grr_rslms_cb(struct msgb *m, struct lapdm_entity *e, void *c) { return 0; }
int modem_rlcmac_init(struct osmocom_ms *m) { return 0; }
int modem_vty_init(void) { return 0; }
int modem_vty_go_parent(struct vty *v) { return 0; }

static struct osmocom_ms *ms;
static struct osmobb_apn *apn;

/* What the phone sent, by the GMM or SM message type. */
static unsigned sent[256], frames, packets, dm, xid;
static uint8_t last[256][300], last_frame[1600];
static unsigned last_len[256], last_frame_len;
static uint32_t last_tlli;
/* the interface */
static bool up;
static unsigned downs, received;
static uint8_t packet[2000];
static size_t packet_len;
static int addr_result;

int __wrap_osmo_netdev_add_addr(struct osmo_netdev *n, const struct osmo_sockaddr *a, uint8_t p) {
	return addr_result;
}

int __wrap_osmo_netdev_ifupdown(struct osmo_netdev *n, bool ifup) {
	downs += up && !ifup;
	up = ifup;
	return 0;
}

int __wrap_osmo_tundev_open(struct osmo_tundev *t) { return 0; }

int __wrap_osmo_tundev_send(struct osmo_tundev *t, struct msgb *m) {
	received++;
	packet_len = msgb_length(m);
	memcpy(packet, msgb_data(m), packet_len);
	msgb_free(m);
	return 0;
}

int __wrap_osmo_gprs_rlcmac_prim_upper_down(struct osmo_gprs_rlcmac_prim *p) {
	if (p->oph.sap == OSMO_GPRS_RLCMAC_SAP_GRR) {
		const uint8_t *f = p->grr.ll_pdu;
		unsigned len = p->grr.ll_pdu_len;

		frames++;
		last_tlli = p->grr.tlli;
		last_frame_len = len;
		memcpy(last_frame, f, len);
		if ((f[1] & 0xe0) == 0xe0) { /* U format */
			dm += (f[1] & 15) == 1;
			xid += (f[1] & 15) == 11;
		} else if ((f[0] & 15) == 1) {
			sent[f[4]]++;
			last_len[f[4]] = len - 6;
			memcpy(last[f[4]], f + 3, len - 6);
		} else {
			packets++;
		}
	}
	msgb_free(p->oph.msg);
	return 0;
}

/* ---- the clock ---- */

static struct timespec now = {.tv_sec = 1000};

int __wrap_osmo_clock_gettime(clockid_t id, struct timespec *ts) {
	*ts = now;
	return 0;
}

int __wrap_osmo_gettimeofday(struct timeval *tv, struct timezone *tz) {
	tv->tv_sec = now.tv_sec;
	tv->tv_usec = now.tv_nsec / 1000;
	return 0;
}

static void wait_s(unsigned seconds) {
	time_t end = now.tv_sec + seconds;

	for (;;) {
		osmo_timers_prepare();
		osmo_timers_update();
		osmo_timers_prepare();
		const struct timeval *next = osmo_timers_nearest();
		if (next && !next->tv_sec && !next->tv_usec)
			continue;
		if (now.tv_sec >= end)
			return;
		long step = next ? next->tv_sec + (next->tv_usec > 0) : end - now.tv_sec;
		now.tv_sec += OSMO_MIN(step, end - now.tv_sec);
	}
}

/* ---- the network ---- */

static unsigned nu[16];

/* f has room for the FCS */
static void frame(uint8_t *f, unsigned len) {
	uint32_t c = gprs_llc_fcs(f, len);

	f[len] = c;
	f[len + 1] = c >> 8;
	f[len + 2] = c >> 16;
	osmo_gprs_llc_prim_lower_up(osmo_gprs_llc_prim_alloc_grr_unitdata_ind(last_tlli, f, len + 3));
}

static void ui(unsigned sapi, const uint8_t *d, unsigned len) {
	uint8_t f[1700];
	unsigned n = nu[sapi]++;

	f[0] = 0x40 | sapi;
	f[1] = 0xc0 | (n >> 6 & 7);
	f[2] = (n & 63) << 2 | 1;
	memcpy(f + 3, d, len);
	frame(f, len + 3);
}

#define GMM(...)                                                                                   \
	do {                                                                                       \
		uint8_t m_[] = {__VA_ARGS__};                                                      \
		ui(1, m_, sizeof(m_));                                                             \
	} while (0)
#define PTMSI 0xc0, 0x00, 0x00, 0x01
/* READY 32 s, T3312 6 min, signature 123456, T3302 4 min */
#define ATTACH_ACCEPT()                                                                            \
	GMM(8, 2, 0x01, 0x26, 4, 0x62, 0xf2, 0x10, 0, 1, 1, 0x19, 0x12, 0x34, 0x56, 0x17, 0x10, 0x18, 5, \
	    0xf4, PTMSI, 0x2a, 1, 0x24)
/* TI 0 with the flag: the MS began the transaction */
#define PDP_ACCEPT(sapi)                                                                           \
	GMM(0x8a, 0x42, sapi, 14, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0x2b, 6, 1, 0x21, 10, 0, 0, 5)

enum { ATT_REQ = 1, ATT_COMPL = 3, DET_REQ = 5, DET_ACC = 6, RAU_REQ = 8, AUTH_RESP = 0x13,
       PDP_REQ = 0x41, DEACT_REQ = 0x46, DEACT_ACC = 0x47, REQ_PDP_REJ = 0x45, SM_STATUS = 0x55 };

static struct gprs_gmm_entity *gmme(void) {
	return llist_first_entry(&g_gmm_ctx->gmme_list, struct gprs_gmm_entity, list);
}

static void attach(void) {
	modem_gprs_attach_if_needed(ms);
	wait_s(0);
	assert(app_data.modem_state == MODEM_ST_ATTACHING);
}

static void online(void) {
	attach();
	assert(sent[ATT_REQ] == 1 && !up);
	ATTACH_ACCEPT();
	assert(app_data.modem_state == MODEM_ST_ATTACHED && sent[ATT_COMPL] == 1);
	assert(sent[PDP_REQ] == 1);
	PDP_ACCEPT(3);
	assert(apn->fsm.fi->state == APN_ST_ACTIVE && up);
}

/* One IP packet up. Returns the number of LLC frames that left. */
static unsigned ip(void) {
	uint8_t p[60] = {0x45, 0, 0, 60, 0, 0, 0, 0, 64, 17, 0, 0, 10, 0, 0, 5, 8, 8, 8, 8};
	unsigned before = packets;

	modem_sndcp_sn_unitdata_req(apn, p, sizeof(p));
	return packets - before;
}

static void cell(uint16_t mnc, uint16_t lac, uint8_t rac) {
	ms->cellsel.sel_cgi.lai.plmn.mcc = 262;
	ms->cellsel.sel_cgi.lai.plmn.mnc = mnc;
	ms->cellsel.sel_cgi.lai.lac = lac;
	ms->cellsel.sel_si.gprs.rac = rac;
	ms->cellsel.sel_si.si13 = 1;
	osmo_l23_gprs_cell(ms);
	wait_s(0);
}

static void expect_off(void) {
	assert(app_data.modem_state == MODEM_ST_IDLE && !up && apn->fsm.fi->state == APN_ST_INACTIVE);
	assert(gmme()->ms_fsm.fi->state == GPRS_GMM_MS_ST_DEREGISTERED);
}

static void rau(void) {
	gprs_gmm_ms_fsm_ctx_request_rau(&gmme()->ms_fsm, GPRS_GMM_UPD_TYPE_PERIODIC);
}

/* ---- LLC ---- */

static void t_sack(void) {
	online();
	uint8_t i[260] = {0x43, 0x80, 0x00, 0x03}; /* I+S with SACK, K = 3 of 5 octets */
	memset(i + 4, 0xa5, 200);
	for (unsigned len = 1; len <= 204; len++)
		frame(i, len);
	uint8_t s[260] = {0x43, 0x80 | 0x40 >> 6, 0x03}; /* a bitmap longer than 32 octets */
	memset(s + 3, 0xa5, 250);
	frame(s, 203);
	s[1] = 0xa0; /* S format */
	for (unsigned len = 1; len <= 253; len++) {
		uint8_t f[260];
		memcpy(f, s, len);
		f[2] = 3;
		frame(f, len);
	}
	assert(ip() == 1);
}

static void t_unknown_sapi(void) {
	online();
	uint8_t f[8] = {0x45, 0xf7}; /* SABM for SAPI 5 */
	frame(f, 2);
	assert(dm == 1);
	assert(last_frame[0] == 0x45 && last_frame[1] == 0xf1); /* a response, F as P was */
	assert(ip() == 1);
}

static void t_xid(void) {
	online();
	/* N201-U 500, and SNDCP's version 0 with RFC 1144 for NSAPI 6 */
	uint8_t f[40] = {0x43, 0xfb, 0x16, 0x01, 0xf4, 0xac, 0x30, 0, 1, 0, 2, 7, 0x80, 0, 4, 0x12, 0, 0x40, 0x0f};
	const unsigned len = 19;
	frame(f, len);
	assert(xid == 1);
	assert(last_frame[0] == 0x43 && last_frame[1] == 0xfb); /* a response of the MS, TS 44.064 6.2.2 */
	assert(memmem(last_frame, last_frame_len, f + 2, 3));
	for (unsigned cut = 2; cut < len; cut++) {
		uint8_t g[40];
		memcpy(g, f, cut);
		frame(g, cut);
	}
	for (unsigned i = 2; i < len; i++) {
		for (unsigned v = 0; v < 256; v++) {
			uint8_t g[40];
			memcpy(g, f, len);
			g[i] = v;
			frame(g, len);
		}
	}
	unsigned before = xid;
	frame(f, len);
	assert(xid == before + 1);
}

/* ---- SNDCP ---- */

static void segment(bool first, bool more, unsigned seg, unsigned npdu, uint8_t fill, unsigned len) {
	uint8_t d[1700], n = 0;

	d[n++] = 0x20 | first << 6 | more << 4 | 6; /* SN-UNITDATA, NSAPI 6 */
	if (first)
		d[n++] = 0;
	d[n++] = seg << 4 | npdu >> 8;
	d[n++] = npdu;
	memset(d + n, fill, len);
	ui(3, d, n + len);
}

static void t_segments(void) {
	online();
	segment(true, false, 0, 1, 1, 100);
	assert(received == 1 && packet_len == 100);
	segment(true, true, 0, 2, 0x11, 400);
	segment(false, true, 1, 2, 0x22, 400);
	segment(false, false, 2, 2, 0x33, 300);
	assert(received == 2 && packet_len == 1100);
	assert(packet[0] == 0x11 && packet[400] == 0x22 && packet[1099] == 0x33);
	/* without the first one, repeated, and of another N-PDU */
	segment(false, true, 1, 3, 0x22, 400);
	segment(false, false, 2, 3, 0x33, 300);
	segment(true, true, 0, 4, 0x11, 400);
	segment(true, true, 0, 4, 0x11, 400);
	segment(false, true, 1, 4, 0x22, 400);
	segment(false, true, 1, 4, 0x22, 400);
	segment(false, false, 2, 5, 0x33, 300);
	assert(received <= 3);
	/* longer than an N-PDU can be */
	unsigned before = received;
	segment(true, true, 0, 6, 1, 490);
	for (unsigned i = 1; i < 15; i++)
		segment(false, i < 14, i, 6, 1, 490);
	assert(received == before);
	for (unsigned len = 0; len < 5; len++) {
		uint8_t d[5] = {0x66, 0, 0, 7, 1};
		ui(3, d, len);
		d[0] = 0x26;
		ui(3, d, len);
	}
	segment(true, true, 0, 7, 0x11, 400);
	segment(false, false, 1, 7, 0x22, 300);
	assert(packet_len == 700 && packet[699] == 0x22);
}

/* ---- GMM ---- */

/* Every type, cut anywhere, in every state: none ends the stack. */
static void t_messages(void) {
	online();
	for (unsigned round = 0; round < 3; round++) {
		for (unsigned pd = 0; pd < 256; pd++) {
			for (unsigned type = 0; type < 256; type++) {
				/* these end the attach, which is tested below */
				if (round == 2 && (pd & 15) == 8 && (type == 5 || type == 0x14))
					continue;
				uint8_t m[24] = {pd, type};
				memset(m + 2, round * 0x55, sizeof(m) - 2);
				ui(1, m, round * 11 + 1 + (round > 0));
			}
		}
	}
}

static void t_unanswered(void) {
	attach();
	uint32_t tlli = last_tlli;
	assert(tlli >> 27 == 0xf); /* random, TS 23.003 2.6 */
	wait_s(74);
	assert(sent[ATT_REQ] == 5 && last_tlli == tlli);
	wait_s(1);
	assert(app_data.modem_state == MODEM_ST_IDLE);
	/* asked again by every packet idle: T3311 is kept */
	for (unsigned i = 0; i < 14; i++) {
		modem_gprs_attach_if_needed(ms);
		wait_s(1);
	}
	assert(sent[ATT_REQ] == 5);
	wait_s(1);
	assert(sent[ATT_REQ] == 6 && app_data.modem_state == MODEM_ST_ATTACHING);
	wait_s(4 * 90 - 15);
	assert(sent[ATT_REQ] == 25 && app_data.modem_state == MODEM_ST_IDLE);
	wait_s(719); /* T3302 */
	assert(sent[ATT_REQ] == 25);
	wait_s(2);
	assert(sent[ATT_REQ] == 26);
	/* a day without an answer: 25 requests in each 1155 s */
	wait_s(24 * 3600);
	assert(sent[ATT_REQ] < 26 + 25 * 76);
	while (app_data.modem_state != MODEM_ST_ATTACHING)
		wait_s(1);
	ATTACH_ACCEPT();
	assert(app_data.modem_state == MODEM_ST_ATTACHED);
}

static void t_new_area(void) {
	cell(1, 1, 1);
	assert(sent[ATT_REQ] == 1);
	wait_s(449);
	assert(sent[ATT_REQ] == 25);
	cell(1, 1, 1);
	wait_s(60);
	assert(sent[ATT_REQ] == 25);
	cell(1, 1, 2);
	assert(sent[ATT_REQ] == 26);
}

static void reject_attach(uint8_t cause) {
	cell(1, 1, 1);
	assert(sent[ATT_REQ] == 1);
	GMM(8, 4, cause);
	expect_off();
	assert(ms->subscr.gprs.ptmsi == GSM_RESERVED_TMSI);
	cell(1, 1, 1);
	cell(1, 1, 2);
	modem_gprs_attach_if_needed(ms);
	wait_s(12 * 3600);
	assert(sent[ATT_REQ] == 1);
}

static void t_refused_sim(void) {
	reject_attach(7);
	cell(2, 2, 1);
	wait_s(3 * 24 * 3600);
	assert(sent[ATT_REQ] == 1);
	osmo_l23_gprs_sim_removed(ms);
	attach(); /* another SIM */
	assert(sent[ATT_REQ] == 2);
}

static void t_refused_plmn(void) {
	reject_attach(14);
	cell(1, 2, 1);
	assert(sent[ATT_REQ] == 1);
	cell(2, 1, 1);
	assert(sent[ATT_REQ] == 2);
}

static void t_refused_area(void) {
	reject_attach(12);
	cell(1, 2, 1);
	assert(sent[ATT_REQ] == 2);
	GMM(8, 4, 15);
	cell(1, 1, 1);
	assert(sent[ATT_REQ] == 2);
	wait_s(25 * 3600); /* forgotten after a day */
	assert(sent[ATT_REQ] > 2);
}

static void t_congestion(void) {
	cell(1, 1, 1);
	GMM(8, 4, 22, 0x3a, 1, 0x3e); /* T3346 30 min */
	expect_off();
	wait_s(900);
	cell(1, 1, 2);
	wait_s(895);
	assert(sent[ATT_REQ] == 1);
	wait_s(10);
	assert(sent[ATT_REQ] == 2);
	GMM(8, 4, 22); /* without it: T3311 */
	wait_s(14);
	assert(sent[ATT_REQ] == 2);
	wait_s(2);
	assert(sent[ATT_REQ] == 3);
}

static void t_identity(void) {
	online();
	assert(ms->subscr.gprs.ptmsi == 0xc0000001 && ms->subscr.gprs.ptmsi_sig == 0x123456);
	GMM(8, 0x10, 5, 0xf4, 0xc0, 0, 0, 2, 0x62, 0xf2, 0x10, 0, 1, 1, 0, 0x19, 0xab, 0xcd, 0xef);
	assert(sent[0x11] == 1 && last_tlli == 0xc0000002);
	assert(ip() == 1 && last_tlli == 0xc0000002);
	GMM(8, 5, 0x01);
	wait_s(0);
	assert(sent[ATT_REQ] == 2);
	assert(last_tlli == 0x80000002); /* the foreign TLLI of the P-TMSI */
	const uint8_t sig[] = {0x19, 0xab, 0xcd, 0xef}, id[] = {5, 0xf4, 0xc0, 0, 0, 2};
	assert(memmem(last[ATT_REQ], last_len[ATT_REQ], sig, sizeof(sig)));
	assert(memmem(last[ATT_REQ], last_len[ATT_REQ], id, sizeof(id)));
}

/* The accept again, with another P-TMSI: SM ends the context under the new TLLI. */
static void t_accept_repeated(void) {
	online();
	GMM(8, 2, 0x01, 0x26, 4, 0x62, 0xf2, 0x10, 0, 1, 1, 0x18, 5, 0xf4, 0xc0, 0, 0, 2);
	assert(sent[ATT_COMPL] == 2 && up);
	assert(ip() == 1 && last_tlli == 0xc0000002);
	GMM(0x8a, 0x46, 38);
	assert(sent[DEACT_ACC] == 1 && !up);
	assert(llist_empty(&g_sndcp_ctx->snme_list));
}

static void t_detach_reattach(void) {
	online();
	wait_s(100);
	GMM(8, 5, 0x01);
	assert(sent[DET_ACC] == 1);
	expect_off();
	wait_s(0);
	assert(sent[ATT_REQ] == 2);
	ATTACH_ACCEPT();
	PDP_ACCEPT(3);
	assert(up && ip() == 1);
}

/* The network accepts the attach and ends it at once, always. */
static void t_detach_loop(void) {
	attach();
	for (unsigned i = 0; i < 12 * 3600; i++) {
		if (app_data.modem_state == MODEM_ST_ATTACHING) {
			ATTACH_ACCEPT();
			GMM(8, 5, 0x01);
		}
		wait_s(1);
	}
	assert(sent[ATT_REQ] > 100 && sent[ATT_REQ] < 900); /* five in 300 s: T3302 is 4 min here */
}

static void t_detach_network(void) {
	online();
	GMM(8, 5, 0x03); /* IMSI: packet service stays */
	assert(sent[DET_ACC] == 1 && up);
	GMM(8, 5, 0x02, 0x25, 2); /* the same */
	assert(sent[DET_ACC] == 2 && up);
	GMM(8, 5, 0x02);
	assert(sent[DET_ACC] == 3);
	expect_off();
	wait_s(239); /* T3302 of the accept */
	assert(sent[ATT_REQ] == 1);
	wait_s(2);
	assert(sent[ATT_REQ] == 2);
	ATTACH_ACCEPT();
	GMM(8, 5, 0x02, 0x25, 7);
	expect_off();
	wait_s(24 * 3600);
	assert(sent[ATT_REQ] == 2);
}

static void t_radio_off(void) {
	online();
	osmo_l23_gprs_sim_removed(ms);
	expect_off();
	assert(sent[DET_REQ] == 1);
	const uint8_t want[] = {8, 5, 0x09, 0x18, 5, 0xf4, PTMSI, 0x19, 3, 0x12, 0x34, 0x56};
	assert(last_len[DET_REQ] == sizeof(want) && !memcmp(last[DET_REQ], want, sizeof(want)));
	wait_s(3600);
	assert(sent[DET_REQ] == 1 && sent[ATT_REQ] == 1);
	attach();
	assert(sent[ATT_REQ] == 2);
	/* and in the middle of an attach */
	osmo_l23_gprs_sim_removed(ms);
	expect_off();
	wait_s(3600);
	assert(sent[ATT_REQ] == 2);
}

static void t_rau_unanswered(void) {
	online();
	rau();
	assert(sent[RAU_REQ] == 1);
	assert(!ip()); /* LLC is suspended */
	wait_s(74);
	assert(sent[RAU_REQ] == 5);
	wait_s(1);
	assert(ip() && up); /* T3311, with LLC working */
	wait_s(15);
	assert(sent[RAU_REQ] == 6);
	GMM(8, 9, 0x00, 0x26, 0x62, 0xf2, 0x10, 0, 1, 1);
	assert(ip() == 1);
	rau();
	unsigned before = sent[RAU_REQ];
	wait_s(4 * 90 + 76);
	assert(sent[RAU_REQ] == before + 24);
	expect_off();
	wait_s(718); /* T3302: the default, since the last accept had none */
	assert(sent[ATT_REQ] == 1);
	wait_s(2);
	assert(sent[ATT_REQ] == 2);
}

static void t_rau_refused(void) {
	online();
	wait_s(100);
	rau();
	GMM(8, 0x0b, 17, 0); /* network failure */
	assert(up && ip());
	wait_s(16);
	assert(sent[RAU_REQ] == 2);
	GMM(8, 0x0b, 10, 0); /* implicitly detached */
	expect_off();
	wait_s(0);
	assert(sent[ATT_REQ] == 2);
	ATTACH_ACCEPT();
	PDP_ACCEPT(3);
	assert(up);
	rau();
	GMM(8, 0x0b, 8, 0);
	expect_off();
	wait_s(24 * 3600);
	assert(sent[ATT_REQ] == 2 && sent[RAU_REQ] == 3);
}

static void t_auth_reject(void) {
	online();
	GMM(8, 0x14);
	expect_off();
	wait_s(24 * 3600);
	assert(sent[ATT_REQ] == 1);
	assert(ms->subscr.gprs.ptmsi == GSM_RESERVED_TMSI);
}

/* ---- SM ---- */

static void t_pdp_request(void) {
	attach();
	ATTACH_ACCEPT();
	assert(last[PDP_REQ][0] == 0x0a); /* TI flag 0, TS 24.007 11.2.3.1.3 */
	GMM(0x8a, 0x42, 3); /* cut off */
	wait_s(0);
	assert(!up);
	wait_s(3600);
	assert(!up && app_data.modem_state == MODEM_ST_ATTACHED);
	assert(sent[PDP_REQ] > 5 && sent[PDP_REQ] < 60);
}

static void t_pdp_unanswered(void) {
	attach();
	ATTACH_ACCEPT();
	wait_s(149);
	assert(sent[PDP_REQ] == 5 && apn->fsm.fi->state == APN_ST_ACTIVATING);
	wait_s(1);
	assert(apn->fsm.fi->state == APN_ST_INACTIVE);
	wait_s(59);
	assert(sent[PDP_REQ] == 5);
	wait_s(2);
	assert(sent[PDP_REQ] == 6);
	PDP_ACCEPT(3);
	assert(up && ip());
}

static void t_pdp_refused(void) {
	static const unsigned pause[] = {60, 120, 240, 480, 720, 720};

	cell(1, 1, 1);
	ATTACH_ACCEPT();
	for (unsigned i = 0; i < ARRAY_SIZE(pause); i++) {
		assert(sent[PDP_REQ] == i + 1);
		GMM(0x8a, 0x43, 26);
		wait_s(pause[i] - 1);
		assert(sent[PDP_REQ] == i + 1);
		wait_s(1);
	}
	GMM(0x8a, 0x43, 33); /* not subscribed */
	wait_s(24 * 3600);
	assert(sent[PDP_REQ] == ARRAY_SIZE(pause) + 1 && app_data.modem_state == MODEM_ST_ATTACHED);
	cell(2, 1, 1);
	assert(sent[PDP_REQ] == ARRAY_SIZE(pause) + 2);
}

static void t_pdp_deactivated(void) {
	online();
	wait_s(120);
	GMM(0x8a, 0x46, 39); /* reactivation requested */
	assert(sent[DEACT_ACC] == 1 && last[DEACT_ACC][0] == 0x0a);
	assert(!up && app_data.modem_state == MODEM_ST_ATTACHED);
	wait_s(1);
	assert(sent[PDP_REQ] == 2);
	PDP_ACCEPT(3);
	assert(up && ip() == 1);
	GMM(0x8a, 0x46, 39); /* and at once again */
	wait_s(30);
	assert(sent[PDP_REQ] == 2);
	wait_s(100);
	assert(sent[PDP_REQ] == 3);
	PDP_ACCEPT(3);
	/* a routing area update without the context */
	rau();
	GMM(8, 9, 0x00, 0x26, 0x62, 0xf2, 0x10, 0, 1, 1, 0x32, 2, 0, 0);
	assert(!up);
}

static void t_pdp_sapi(void) {
	attach();
	ATTACH_ACCEPT();
	PDP_ACCEPT(5);
	assert(up && ip() == 1 && (last_frame[0] & 15) == 5);
	const uint8_t d[] = {0x66, 0, 0, 1, 0x45, 1, 2, 3};
	ui(5, d, sizeof(d));
	assert(received == 1 && packet_len == 4);
	GMM(0x8a, 0x46, 36);
	wait_s(61);
	assert(sent[PDP_REQ] == 2);
	PDP_ACCEPT(7); /* SMS's */
	assert(!up && sent[DEACT_REQ] == 1);
	wait_s(121);
	PDP_ACCEPT(3);
	assert(up);
}

static void t_pdp_address(void) {
	addr_result = -1;
	attach();
	ATTACH_ACCEPT();
	PDP_ACCEPT(3);
	assert(!up && sent[DEACT_REQ] == 1 && apn->fsm.fi->state == APN_ST_INACTIVE);
	addr_result = 0;
	wait_s(61);
	PDP_ACCEPT(3);
	assert(up && ip() == 1);
}

static void t_sm_messages(void) {
	online();
	GMM(0x0a, 0x44, 4, 0x2b, 6, 1, 0x21, 10, 0, 0, 6); /* a context from the network */
	assert(sent[REQ_PDP_REJ] == 1 && last[REQ_PDP_REJ][0] == 0x8a);
	GMM(0x8a, 0x7f);
	assert(sent[SM_STATUS] == 1 && last[SM_STATUS][2] == 97);
	assert(up);
	GMM(0x8a, 0x55, 81); /* invalid transaction identifier */
	assert(!up);
}

static const struct {
	const char *name;
	void (*run)(void);
} tests[] = {
	{"sack", t_sack}, {"unknown_sapi", t_unknown_sapi}, {"xid", t_xid}, {"segments", t_segments},
	{"messages", t_messages}, {"unanswered", t_unanswered}, {"new_area", t_new_area},
	{"refused_sim", t_refused_sim}, {"refused_plmn", t_refused_plmn},
	{"refused_area", t_refused_area}, {"congestion", t_congestion}, {"identity", t_identity},
	{"accept_repeated", t_accept_repeated}, {"detach_reattach", t_detach_reattach}, {"detach_loop", t_detach_loop},
	{"detach_network", t_detach_network}, {"radio_off", t_radio_off},
	{"rau_unanswered", t_rau_unanswered}, {"rau_refused", t_rau_refused},
	{"auth_reject", t_auth_reject}, {"pdp_request", t_pdp_request},
	{"pdp_unanswered", t_pdp_unanswered}, {"pdp_refused", t_pdp_refused},
	{"pdp_deactivated", t_pdp_deactivated}, {"pdp_sapi", t_pdp_sapi},
	{"pdp_address", t_pdp_address}, {"sm_messages", t_sm_messages},
};

int main(int argc, char **argv) {
	static struct osmo_fsm_inst grr = {.state = GRR_ST_PACKET_IDLE};
	extern const struct log_info log_info;

	l23_ctx = talloc_named_const(NULL, 0, "test");
	msgb_talloc_ctx_init(l23_ctx, 0);
	osmo_init_logging2(l23_ctx, &log_info);
	log_set_use_color(osmo_stderr_target, 0);
	log_set_log_level(osmo_stderr_target, getenv("VERBOSE") ? LOGL_DEBUG : LOGL_FATAL);

	INIT_LLIST_HEAD(&ms_list);
	ms = talloc_zero(l23_ctx, struct osmocom_ms);
	ms->name = "1";
	INIT_LLIST_HEAD(&ms->gprs.apn_list);
	llist_add(&ms->entity, &ms_list);
	ms->grr_fi = &grr;
	ms->subscr.ms = ms;
	ms->subscr.sim_valid = true;
	ms->subscr.gprs.ptmsi = GSM_RESERVED_TMSI;
	ms->subscr.gprs.ptmsi_sig = GSM_RESERVED_TMSI;
	strcpy(ms->subscr.imsi, "001010000000001");
	strcpy(ms->settings.imei, "350000000000001");
	strcpy(ms->settings.imeisv, "3500000000000010");
	app_data.ms = ms;
	assert(!modem_llc_init(ms, NULL) && !modem_sndcp_init(ms) && !modem_gmm_init(ms) && !modem_sm_init(ms));
	apn = apn_alloc(ms, "internet");
	assert(apn);
	apn->cfg.apn_type_mask = APN_TYPE_IPv4;
	osmo_fsm_inst_dispatch(apn->fsm.fi, APN_EV_GPRS_ALLOWED, &(bool){true});

	for (unsigned i = 0; i < ARRAY_SIZE(tests); i++) {
		if (argc > 1 && !strcmp(argv[1], tests[i].name)) {
			tests[i].run();
			return 0;
		}
	}
	return 2;
}
