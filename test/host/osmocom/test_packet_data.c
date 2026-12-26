/* SPDX-License-Identifier: MIT */
/*
 * LLC, SNDCP, GMM, SM, the modem app's glue and the port's retry policy against a scripted network
 * (patches/llc-peer-frames.patch, sndcp-peer-frames.patch, gmm-procedures.patch,
 * sm-procedures.patch, gmm-mobility.patch, modem-*.patch, common-apn-fsm.patch and port/inproc's
 * l23_gprs_retry.c, l23_gprs_area.c and l23_gprs_sim.c). RLC/MAC, MM, the SIM and the TUN are cut off,
 * and the clock is the test's.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <osmocom/bb/common/apn.h>
#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/sim.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_rr.h>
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

#include <errno.h>
#include <siegsm/l23/osmo_l23_apn.h>

#include "l23_gprs_area.h"
#include "l23_gprs_retry.h"
#include "l23_gprs_sim.h"

bool osmo_l23_gprs_suspend(struct osmocom_ms *ms, uint8_t request[11]);
void osmo_l23_gprs_circuit_over(struct osmocom_ms *ms, bool resumed);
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

/* ---- MM ---- */

static unsigned mm_updates, mm_refusals, mm_own, mm_detached, equivalents;
static bool mm_lost;
static uint8_t mm_cause;
static uint32_t mm_tmsi;

void siegsm_mm_gprs_updated(struct osmocom_ms *m, const struct osmo_location_area_id *lai,
                            const struct osmo_mobile_identity *mi) {
	mm_updates++;
	m->subscr.lai = *lai;
	m->subscr.imsi_attached = true;
	m->subscr.ustate = GSM_SIM_U1_UPDATED;
	if (mi)
		m->subscr.tmsi = mm_tmsi = mi->type == GSM_MI_TYPE_TMSI ? mi->tmsi : GSM_RESERVED_TMSI;
}

void siegsm_mm_gprs_refused(struct osmocom_ms *m, uint8_t cause) {
	mm_refusals++;
	mm_cause = cause;
}

/* As gsm48_mm.c, it asks again. */
void siegsm_mm_gprs_update_due(struct osmocom_ms *m, bool lost) {
	mm_lost = lost;
	if (lost)
		m->subscr.ustate = GSM_SIM_U2_NOT_UPDATED;
	if (!osmo_l23_gprs_updates_mm(m, false))
		mm_own++;
}

void siegsm_mm_gprs_detached(struct osmocom_ms *m) { mm_detached++; }

int gsm322_del_forbidden_la(struct osmocom_ms *m, const struct osmo_location_area_id *lai) { return 0; }

void siegsm_set_equivalents(struct osmocom_ms *m, const struct osmo_plmn_id *registered,
                            const uint8_t *list, unsigned len) {
	equivalents = len / 3;
}

static struct osmocom_ms *ms;
static struct osmobb_apn *apn;

/* What the phone sent, by the GMM or SM message type. */
static unsigned sent[256], frames, packets, dm, xid, cell_updates;
static uint8_t last[256][300], last_frame[1600];
static unsigned last_len[256], last_frame_len;
static uint32_t last_tlli;
/* the interface */
static bool up;
static unsigned downs, received;
static uint8_t packet[2000];
static size_t packet_len;
static int addr_result;
static unsigned addresses;
static struct osmo_sockaddr address;

int __wrap_osmo_netdev_add_addr(struct osmo_netdev *n, const struct osmo_sockaddr *a, uint8_t p) {
	addresses++;
	address = *a;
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
			cell_updates += (f[1] & 15) == 0; /* NULL, the cell notification */
		} else if ((f[0] & 15) == 1 && len == 6) {
			cell_updates++;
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
#define RAU_ACCEPT(result, rac, ...)                                                               \
	GMM(8, 9, result << 4, 0x26, 0x62, 0xf2, 0x10, 0, 1, rac, ##__VA_ARGS__)
/* TI 0 with the flag: the MS began the transaction */
#define PDP_ACCEPT(sapi)                                                                           \
	GMM(0x8a, 0x42, sapi, 14, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0x2b, 6, 1, 0x21, 10, 0, 0, 5)

enum { ATT_REQ = 1, ATT_COMPL = 3, DET_REQ = 5, DET_ACC = 6, RAU_REQ = 8, RAU_COMPL = 10, AUTH_RESP = 0x13,
       PDP_REQ = 0x41, DEACT_REQ = 0x46, DEACT_ACC = 0x47,
       MOD_ACC = 0x49, REQ_PDP_REJ = 0x45, SM_STATUS = 0x55 };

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

static void cell_id(uint16_t id) {
	ms->cellsel.sel_cgi.cell_identity = id;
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
	wait_s(11 * 3600);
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
	wait_s(12 * 3600);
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
	wait_s(3500);
	assert(sent[ATT_REQ] == 2);
	wait_s(200); /* forgotten 12 hours after the first one was refused, as for calls */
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
	assert(!ip() && up); /* T3311, still without the network's answer */
	wait_s(15);
	assert(sent[RAU_REQ] == 6);
	RAU_ACCEPT(0, 1);
	assert(ip() == 1);
	rau();
	unsigned before = sent[RAU_REQ];
	wait_s(4 * 90 + 76);
	assert(sent[RAU_REQ] == before + 24);
	/* still registered, and the P-TMSI names it no longer without its area */
	assert(app_data.modem_state == MODEM_ST_ATTACHED && up && !ip());
	assert(gmme()->tlli == 0x80000001);
	assert(ms->subscr.gprs.gu_state == GSM_SIM_GU2_NOT_UPDATED);
	wait_s(717); /* T3302: the default, since the last accept had none */
	assert(sent[RAU_REQ] == before + 24);
	wait_s(3);
	assert(sent[RAU_REQ] == before + 25 && sent[ATT_REQ] == 1);
	RAU_ACCEPT(0, 1);
	assert(ip() == 1 && last_tlli == 0xc0000001);
}

static void t_rau_refused(void) {
	online();
	wait_s(100);
	rau();
	GMM(8, 0x0b, 17, 0); /* network failure */
	assert(up && !ip());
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

/* ---- moving ---- */

static void t_cell_update(void) {
	cell(1, 1, 1);
	online();
	gprs_gmm_gmme_ready_timer_start(gmme()); /* RLC/MAC's, with every LLC frame */
	cell_id(2);
	assert(cell_updates == 1 && !sent[RAU_REQ]);
	osmo_l23_gprs_cell(ms);
	assert(cell_updates == 1);
	assert(last_tlli == 0xc0000001 && ip() == 1);
	osmo_timer_del(&gmme()->t3314); /* STANDBY */
	cell_id(3);
	assert(cell_updates == 1 && !sent[RAU_REQ]);
	/* the network does not know where to send the answer */
	rau();
	cell_id(4);
	assert(cell_updates == 2 && sent[RAU_REQ] == 1);
	RAU_ACCEPT(0, 1);
}

static void t_area(void) {
	cell(1, 1, 1);
	online();
	cell(1, 1, 2);
	assert(sent[RAU_REQ] == 1 && last_tlli == 0x80000001);
	assert((last[RAU_REQ][2] & 7) == 0 && !cell_updates);
	const uint8_t old[] = {0x62, 0xf2, 0x10, 0, 1, 1}, sig[] = {0x19, 0x12, 0x34, 0x56};
	assert(!memcmp(last[RAU_REQ] + 3, old, sizeof(old)));
	assert(memmem(last[RAU_REQ], last_len[RAU_REQ], sig, sizeof(sig)));
	assert(!ip() && up);
	assert(ms->subscr.gprs.gu_state == GSM_SIM_GU2_NOT_UPDATED);
	RAU_ACCEPT(0, 2);
	assert(!sent[RAU_COMPL]); /* nothing new to acknowledge */
	assert(ip() == 1 && last_tlli == 0xc0000001 && ms->subscr.gprs.rai.rac == 2);
	assert(ms->subscr.gprs.gu_state == GSM_SIM_GU1_UPDATED);
	cell(1, 1, 3);
	assert(sent[RAU_REQ] == 2 && last_tlli == 0x80000001);
	RAU_ACCEPT(0, 3, 0x18, 5, 0xf4, 0xc0, 0, 0, 2);
	assert(sent[RAU_COMPL] == 1 && ip() == 1 && last_tlli == 0xc0000002);
	assert(ms->subscr.gprs.ptmsi == 0xc0000002);
	uint8_t d[] = {0x66, 0, 0, 1, 1, 2, 3, 4};
	ui(3, d, sizeof(d));
	assert(received == 1);
	wait_s(3600);
	assert(app_data.modem_state == MODEM_ST_ATTACHED && sent[ATT_REQ] == 1);
}

static void t_area_attaching(void) {
	cell(1, 1, 1);
	wait_s(61);
	assert(sent[ATT_REQ] == 5);
	cell(1, 1, 2);
	assert(sent[ATT_REQ] == 6);
	wait_s(74); /* all five again */
	assert(sent[ATT_REQ] == 10 && app_data.modem_state == MODEM_ST_ATTACHING);
	cell_id(7);
	assert(cell_updates == 1 && sent[ATT_REQ] == 10);
	ATTACH_ACCEPT();
	assert(app_data.modem_state == MODEM_ST_ATTACHED);
}

static void t_area_updating(void) {
	cell(1, 1, 1);
	online();
	cell(1, 1, 2);
	wait_s(61);
	assert(sent[RAU_REQ] == 5);
	cell(1, 2, 2);
	assert(sent[RAU_REQ] == 6);
	wait_s(74);
	assert(sent[RAU_REQ] == 10);
	/* between two attempts, back where it was registered */
	wait_s(5);
	assert(sent[RAU_REQ] == 10);
	cell(1, 1, 1);
	assert(sent[RAU_REQ] == 11 && !cell_updates);
	RAU_ACCEPT(0, 1);
	assert(ip() == 1);
	wait_s(60);
	assert(sent[RAU_REQ] == 11);
}

static void t_area_refused(void) {
	cell(1, 1, 1);
	online();
	cell(1, 2, 1);
	GMM(8, 0x0b, 13, 0);
	assert(app_data.modem_state == MODEM_ST_ATTACHED && up && !ip());
	assert(ms->subscr.gprs.gu_state == GSM_SIM_GU3_ROAMING_NA);
	cell_id(9);
	cell(1, 2, 2);
	wait_s(3600);
	assert(sent[RAU_REQ] == 1 && sent[ATT_REQ] == 1);
	cell(1, 1, 2);
	assert(sent[RAU_REQ] == 2);
	RAU_ACCEPT(0, 2);
	assert(ip() == 1);
}

/* During a connection of the circuit-switched side, and without service. */
static void t_area_busy(void) {
	cell(1, 1, 1);
	online();
	ms->rrlayer.state = GSM48_RR_ST_DEDICATED;
	cell(1, 1, 2);
	wait_s(60);
	assert(!sent[RAU_REQ]);
	ms->rrlayer.state = GSM48_RR_ST_IDLE;
	osmo_l23_gprs_cell(ms);
	assert(sent[RAU_REQ] == 1);
	RAU_ACCEPT(0, 2);
	ms->cellsel.state = GSM322_C7_CAMPED_ANY_CELL;
	cell(1, 1, 3);
	assert(sent[RAU_REQ] == 1);
	ms->cellsel.state = GSM322_C3_CAMPED_NORMALLY;
	cell(1, 1, 3);
	assert(sent[RAU_REQ] == 2);
}

/* A circuit-switched connection for `cause`; returns the suspension's cause. */
static uint8_t circuit(uint8_t cause) {
	static const uint8_t area[] = {0x62, 0xf2, 0x10, 0, 1, 1};
	uint8_t request[11];

	ms->rrlayer.state = GSM48_RR_ST_DEDICATED;
	ms->rrlayer.est_cause = cause;
	assert(osmo_l23_gprs_suspend(ms, request));
	assert(osmo_load32be(request) == gmme()->tlli && !memcmp(request + 4, area, sizeof(area)));
	return request[10];
}

static void circuit_over(bool resumed) {
	ms->rrlayer.state = GSM48_RR_ST_IDLE;
	osmo_l23_gprs_circuit_over(ms, resumed);
	osmo_l23_gprs_cell(ms);
	wait_s(0);
}

static void t_suspended(void) {
	uint8_t request[11];

	assert(!osmo_l23_gprs_suspend(ms, request)); /* not registered yet */
	circuit_over(false);
	online();
	assert(circuit(RR_EST_CAUSE_LOC_UPD) == 1);
	circuit_over(true);
	assert(circuit(RR_EST_CAUSE_ORIG_TCHF) == 0);
	circuit_over(true);
	assert(circuit(RR_EST_CAUSE_ANS_PAG_ANY) == 5);
	circuit_over(true);
	assert(circuit(RR_EST_CAUSE_OTHER_SDCCH) == 3);
	circuit_over(true);
	assert(!sent[RAU_REQ] && up && ip() == 1);

	struct gsm48_mm_conn conn = {.protocol = GSM48_PDISC_SMS};
	llist_add(&conn.list, &ms->mmlayer.mm_conn);
	assert(circuit(RR_EST_CAUSE_OTHER_SDCCH) == 2);
	wait_s(60);
	assert(!sent[RAU_REQ]);
	circuit_over(false); /* the network has not resumed the service */
	assert(sent[RAU_REQ] == 1 && (last[RAU_REQ][2] & 7) == 0);
	assert(ip() == 0);
	RAU_ACCEPT(0, 1);
	assert(up && ip() == 1);
	/* a connection that was never up says nothing */
	circuit_over(false);
	assert(sent[RAU_REQ] == 1);
}

static void t_periodic(void) {
	cell(1, 1, 1);
	online();
	osmo_timer_del(&gmme()->t3314);
	gprs_gmm_gmme_t3312_start(gmme());
	wait_s(359);
	assert(!sent[RAU_REQ]);
	wait_s(1);
	assert(sent[RAU_REQ] == 1 && (last[RAU_REQ][2] & 7) == 3 && last_tlli == 0xc0000001);
	RAU_ACCEPT(0, 1);
	/* due while the phone cannot send it */
	ms->rrlayer.state = GSM48_RR_ST_DEDICATED;
	gprs_gmm_gmme_t3312_start(gmme());
	wait_s(400);
	assert(sent[RAU_REQ] == 1);
	ms->rrlayer.state = GSM48_RR_ST_IDLE;
	osmo_l23_gprs_cell(ms);
	assert(sent[RAU_REQ] == 2 && (last[RAU_REQ][2] & 7) == 3);
}

/* TS 24.008 10.5.5.14: "retry upon entry into a new cell" */
static void t_new_cell_retry(void) {
	cell(1, 1, 1);
	online();
	rau();
	GMM(8, 0x0b, 50, 0);
	wait_s(2);
	osmo_l23_gprs_cell(ms);
	assert(sent[RAU_REQ] == 1);
	cell_id(5);
	assert(sent[RAU_REQ] == 2);
	/* congestion is not over in another cell */
	GMM(8, 0x0b, 22, 0, 0x3a, 1, 0x21);
	cell_id(6);
	wait_s(58);
	assert(sent[RAU_REQ] == 2);
	wait_s(3);
	assert(sent[RAU_REQ] == 3);
}

/* ---- network mode I ---- */

static void mode_1(void) {
	ms->cellsel.sel_si.gprs.nmo = 0;
	assert(osmo_l23_gprs_updates_mm(ms, false));
}

#define COMBINED_ACCEPT(result, ...)                                                               \
	GMM(8, 2, result, 0x26, 4, 0x62, 0xf2, 0x10, 0, 1, 1, 0x19, 0x12, 0x34, 0x56, 0x17, 0x10, 0x18, 5, \
	    0xf4, PTMSI, ##__VA_ARGS__)

static void combined_online(void) {
	mode_1();
	cell(1, 1, 1);
	assert(sent[ATT_REQ] == 1);
	COMBINED_ACCEPT(3, 0x23, 5, 0xf4, 1, 2, 3, 4);
	assert(mm_updates == 1 && mm_tmsi == 0x01020304);
	PDP_ACCEPT(3);
}

static void t_combined(void) {
	mode_1();
	cell(1, 1, 1);
	assert(sent[ATT_REQ] == 1 && (last[ATT_REQ][5] & 7) == 3);
	assert(memchr(last[ATT_REQ] + 20, 0x90, last_len[ATT_REQ] - 20)); /* no TMSI */
	wait_s(0);
	combined_online();
	assert(sent[ATT_COMPL] == 1 && !mm_own);
	wait_s(100);
	assert(!mm_own);
	/* T3212 is covered by the periodic routing area update */
	assert(osmo_l23_gprs_updates_mm(ms, true));
	rau();
	assert((last[RAU_REQ][2] & 7) == 3);
	RAU_ACCEPT(0, 1);
	assert(mm_updates == 1 && !mm_own && osmo_l23_gprs_updates_mm(ms, true));
}

static void t_combined_moved(void) {
	combined_online();
	cell(1, 1, 2);
	assert(sent[RAU_REQ] == 1 && (last[RAU_REQ][2] & 7) == 1);
	/* the identity of the location area alone is worth a COMPLETE */
	RAU_ACCEPT(1, 2, 0x23, 5, 0xf4, 9, 9, 9, 9);
	assert(sent[RAU_COMPL] == 1 && mm_updates == 2 && mm_tmsi == 0x09090909);
	cell(1, 1, 3);
	RAU_ACCEPT(1, 3, 0x23, 8, 0x29, 0x62, 0x10, 0, 0, 0, 0, 0x10); /* the IMSI deletes it */
	assert(sent[RAU_COMPL] == 1 && mm_updates == 3 && mm_tmsi == GSM_RESERVED_TMSI);
	assert(!mm_own);
	/* registered by MM first: with IMSI attach */
	ms->cellsel.sel_si.gprs.nmo = 1;
	cell(1, 1, 4);
	assert(mm_own == 1 && mm_lost && (last[RAU_REQ][2] & 7) == 0);
	RAU_ACCEPT(0, 4);
	ms->subscr.ustate = GSM_SIM_U1_UPDATED;
	ms->cellsel.sel_si.gprs.nmo = 0;
	cell(1, 1, 5);
	assert((last[RAU_REQ][2] & 7) == 2);
}

/* GPRS only: the MSC does not answer the SGSN. */
static void t_combined_partial(void) {
	mode_1();
	cell(1, 1, 1);
	COMBINED_ACCEPT(1, 0x25, 16);
	assert(app_data.modem_state == MODEM_ST_ATTACHED && !mm_updates && !mm_own);
	wait_s(14);
	osmo_l23_gprs_cell(ms);
	assert(!sent[RAU_REQ]);
	wait_s(2);
	assert(sent[RAU_REQ] == 1 && (last[RAU_REQ][2] & 7) == 2);
	RAU_ACCEPT(0, 1, 0x25, 16);
	assert(!mm_own);
	wait_s(20);
	assert(mm_own == 1 && !mm_lost); /* MM has waited long enough */
	unsigned before = sent[RAU_REQ];
	wait_s(60);
	osmo_l23_gprs_cell(ms);
	assert(sent[RAU_REQ] == before && mm_own == 1);
	assert(!osmo_l23_gprs_updates_mm(ms, false));
	cell(1, 2, 1); /* tried again elsewhere */
	assert(osmo_l23_gprs_updates_mm(ms, false));
}

static void t_combined_refused(void) {
	mode_1();
	cell(1, 1, 1);
	GMM(8, 4, 13);
	assert(mm_refusals == 1 && mm_cause == 13 && !mm_own);
	ms->cellsel.sel_cgi.lai.lac = 2;
	assert(osmo_l23_gprs_updates_mm(ms, false));
	cell(1, 2, 1);
	GMM(8, 4, 17); /* network failure */
	assert(mm_refusals == 1 && mm_own == 1);
	cell(1, 3, 1);
	assert(osmo_l23_gprs_updates_mm(ms, false));
	COMBINED_ACCEPT(1, 0x25, 2); /* IMSI unknown in the HLR: for calls only */
	assert(mm_refusals == 2 && mm_cause == 2);
	assert(app_data.modem_state == MODEM_ST_ATTACHED);
	cell(1, 4, 1);
	assert(osmo_l23_gprs_updates_mm(ms, false));
	GMM(8, 0x0b, 8, 0);
	assert(mm_refusals == 3 && mm_cause == 3);
	expect_off();
}

static void t_combined_unanswered(void) {
	mode_1();
	cell(1, 1, 1);
	wait_s(29);
	assert(!mm_own);
	wait_s(1);
	assert(mm_own == 1 && app_data.modem_state == MODEM_ST_ATTACHING);
	wait_s(700);
	assert(mm_own == 1);
	/* not registrable at all: MM's at once */
	ms->subscr.ustate = GSM_SIM_U2_NOT_UPDATED;
	assert(!osmo_l23_gprs_updates_mm(ms, false));
}

static void t_combined_lost(void) {
	combined_online();
	GMM(8, 5, 0x03); /* IMSI detach */
	assert(up && sent[DET_ACC] == 1);
	osmo_l23_gprs_cell(ms);
	assert(sent[RAU_REQ] == 1 && (last[RAU_REQ][2] & 7) == 2);
	RAU_ACCEPT(1, 1);
	assert(mm_updates == 2 && !mm_own);
	/* five updates without an answer */
	cell(1, 1, 2);
	wait_s(4 * 90 + 76);
	assert(mm_own == 1 && mm_lost && up);
}

static void t_combined_detach(void) {
	combined_online();
	assert(osmo_l23_gprs_detaches_mm(ms));
	osmo_l23_gprs_sim_removed(ms);
	assert(sent[DET_REQ] == 1 && last[DET_REQ][2] == 0x0b);
	assert(osmo_l23_gprs_detaches_mm(ms) && !mm_detached);
	osmo_l23_gprs_area_sent(ms);
	wait_s(1);
	assert(mm_detached == 1 && !osmo_l23_gprs_detaches_mm(ms));
}

static void t_si13_late(void) {
	ms->cellsel.sel_si.si13 = 0;
	ms->cellsel.sel_si.gprs.nmo = 0;
	assert(osmo_l23_gprs_updates_mm(ms, false));
	wait_s(2);
	assert(!mm_own);
	cell(1, 1, 1);
	assert(!mm_own && (last[ATT_REQ][5] & 7) == 3);
	COMBINED_ACCEPT(3);
	assert(mm_updates == 1);
	/* it never comes */
	ms->cellsel.sel_si.si13 = 0;
	ms->cellsel.sel_cgi.cell_identity = 9;
	ms->subscr.ustate = GSM_SIM_U2_NOT_UPDATED;
	assert(osmo_l23_gprs_updates_mm(ms, false));
	wait_s(3);
	assert(mm_own == 1);
	/* another mode */
	ms->cellsel.sel_si.si13 = 1;
	ms->cellsel.sel_si.gprs.nmo = 1;
	assert(!osmo_l23_gprs_updates_mm(ms, false));
	ms->cellsel.sel_si.gprs.supported = 0;
	ms->cellsel.sel_si.si13 = 0;
	assert(!osmo_l23_gprs_updates_mm(ms, false));
}

/* The same area, but another network mode: the location area has nobody any longer. */
static void t_mode_change(void) {
	combined_online();
	ms->cellsel.sel_si.gprs.nmo = 1;
	cell_id(4);
	assert(mm_own == 1 && mm_lost);
	assert(!osmo_l23_gprs_updates_mm(ms, true));
	assert(!osmo_l23_gprs_detaches_mm(ms));
}

static void t_request_ies(void) {
	cell(1, 1, 1);
	assert((last[ATT_REQ][5] & 0xf0) == 0x70); /* no key */
	online();
	cell(1, 1, 2);
	const uint8_t *r = last[RAU_REQ];
	const uint8_t status[] = {0x32, 2, 0x40, 0}; /* NSAPI 6 */
	const uint8_t drx[] = {0x27, 10, 0};
	assert((r[2] & 0xf0) == 0x70);
	assert(memmem(r, last_len[RAU_REQ], status, sizeof(status)));
	assert(memmem(r, last_len[RAU_REQ], drx, sizeof(drx)));
	assert(!memchr(r + 20, 0x90, last_len[RAU_REQ] - 20));
}

static void t_equivalent(void) {
	cell(1, 1, 1);
	gmme()->t3314_assigned_sec = 44;
	gprs_gmm_gmme_ready_timer_start(gmme()); /* the request was sent */
	GMM(8, 2, 0x01, 0x26, 4, 0x62, 0xf2, 0x10, 0, 1, 1, 0x4a, 6, 0x62, 0xf2, 0x20, 0x62, 0xf2, 0x30, 0x34, 3,
	    2, 1, 0x11, 0x8c);
	assert(app_data.modem_state == MODEM_ST_ATTACHED && equivalents == 2);
	assert(!sent[ATT_COMPL] && cell_updates == 1 && gmme()->cell_notification);
	cell(1, 1, 2);
	RAU_ACCEPT(0, 2);
	assert(!equivalents && !gmme()->cell_notification);
}

/* ---- the SIM ---- */

static struct msgb *sim_next(uint8_t job, uint16_t file) {
	struct msgb *m = msgb_dequeue(&ms->sim.jobs);

	assert(m);
	assert(((struct sim_hdr *)m->data)->job_type == job && ((struct sim_hdr *)m->data)->file == file);
	return m;
}

/* The card's answer to the job; NULL: an error. */
static void sim_answer(struct msgb *m, const uint8_t *d, unsigned n) {
	const struct sim_hdr *q = (struct sim_hdr *)m->data;
	struct gsm_sim_handler *h;
	struct msgb *a = gsm_sim_msgb_alloc(q->handle, d ? SIM_JOB_OK : SIM_JOB_ERROR);

	memcpy(msgb_put(a, d ? n : 2), d ? d : (const uint8_t[]){SIM_CAUSE_REQUEST_ERROR, 0}, d ? n : 2);
	llist_for_each_entry(h, &ms->sim.handlers, entry) {
		if (h->handle == q->handle) {
			h->cb(ms, a);
			msgb_free(m);
			return;
		}
	}
	assert(0);
}

static const uint8_t key_file[9] = {1, 2, 3, 4, 5, 6, 7, 8, 4};

static void reader(bool files) {
	INIT_LLIST_HEAD(&ms->sim.handlers);
	INIT_LLIST_HEAD(&ms->sim.jobs);
	ms->subscr.sim_type = GSM_SIM_TYPE_L1PHY;
	ms->subscr.sim_handle_update = sim_open(ms, NULL);
	ms->subscr.gprs.rai_valid = files;
	osmo_l23_gprs_area_sim_attached(ms);
	sim_answer(sim_next(SIM_JOB_READ_BINARY, 0x6f52), files ? key_file : NULL, sizeof(key_file));
}

static void expect_loci(uint32_t ptmsi, uint8_t rac, uint8_t status) {
	struct msgb *m = sim_next(SIM_JOB_UPDATE_BINARY, 0x6f53);
	const uint8_t *d = m->data + sizeof(struct sim_hdr);

	assert(m->len == sizeof(struct sim_hdr) + 14);
	assert(osmo_load32be(d) == ptmsi && d[12] == rac && d[13] == status);
	msgb_free(m);
	assert(llist_empty(&ms->sim.jobs));
}

static void t_sim_identity(void) {
	ms->subscr.gprs.ptmsi = 0xc0000007;
	ms->subscr.gprs.ptmsi_sig = 0xabcdef;
	ms->subscr.gprs.rai = (struct gprs_ra_id){.mcc = 262, .mnc = 1, .lac = 1, .rac = 9};
	ms->subscr.gprs.gu_state = GSM_SIM_GU1_UPDATED;
	reader(true);
	cell(1, 1, 1);
	const uint8_t id[] = {5, 0xf4, 0xc0, 0, 0, 7}, sig[] = {0x19, 0xab, 0xcd, 0xef};
	assert(memmem(last[ATT_REQ], last_len[ATT_REQ], id, sizeof(id)));
	assert(memmem(last[ATT_REQ], last_len[ATT_REQ], sig, sizeof(sig)));
	assert((last[ATT_REQ][5] & 0xf0) == 0x40 && last_tlli == 0x80000007);
	assert(llist_empty(&ms->sim.jobs));
	ATTACH_ACCEPT();
	expect_loci(0xc0000001, 1, 0);
	PDP_ACCEPT(3);
	cell(1, 1, 2);
	expect_loci(0xc0000001, 1, 1);
	RAU_ACCEPT(0, 2);
	expect_loci(0xc0000001, 2, 0);
	GMM(8, 0x10, 5, 0xf4, 0xc0, 0, 0, 2, 0x62, 0xf2, 0x10, 0, 1, 2, 0);
	expect_loci(0xc0000002, 2, 0);
	rau();
	RAU_ACCEPT(0, 2);
	assert(llist_empty(&ms->sim.jobs)); /* nothing new */
	cell(1, 2, 2);
	expect_loci(0xc0000002, 2, 1);
	GMM(8, 0x0b, 15, 0);
	expect_loci(0xc0000002, 2, 3);
	cell(1, 3, 1);
	expect_loci(0xc0000002, 2, 1);
	GMM(8, 0x0b, 7, 0);
	msgb_free(sim_next(SIM_JOB_UPDATE_BINARY, 0x6f52));
	expect_loci(0xffffffff, 0xff, 1);
}

static void t_sim_key(void) {
	reader(true);
	uint8_t circuit[8];
	memcpy(circuit, ms->subscr.key, 8);
	ms->subscr.key_seq = 3;
	cell(1, 1, 1);
	/* AUTHENTICATION AND CIPHERING REQUEST, RAND, CKSN 2 */
	GMM(8, 0x12, 0, 0x50, 0x21, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 0x82);
	struct msgb *m = sim_next(SIM_JOB_RUN_GSM_ALGO, 0);
	assert(m->len == sizeof(struct sim_hdr) + 16 && m->data[sizeof(struct sim_hdr) + 15] == 16);
	const uint8_t out[] = {0xa1, 0xa2, 0xa3, 0xa4, 11, 12, 13, 14, 15, 16, 17, 18};
	sim_answer(m, out, sizeof(out));
	assert(sent[AUTH_RESP] == 1 && !memcmp(last[AUTH_RESP] + 3, (uint8_t[]){0x22, 0xa1, 0xa2, 0xa3, 0xa4}, 5));
	m = sim_next(SIM_JOB_UPDATE_BINARY, 0x6f52);
	assert(!memcmp(m->data + sizeof(struct sim_hdr), out + 4, 8) && m->data[sizeof(struct sim_hdr) + 8] == 2);
	msgb_free(m);
	/* the circuit-switched key is another one */
	assert(!memcmp(circuit, ms->subscr.key, 8) && ms->subscr.key_seq == 3);
	assert(llist_empty(&ms->sim.jobs));
	ATTACH_ACCEPT();
	cell(1, 1, 2);
	assert((last[RAU_REQ][2] & 0xf0) == 0x20);
	/* the card fails: no answer, the network asks again */
	GMM(8, 0x12, 0, 0x50, 0x21, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 0x83);
	while ((m = msgb_dequeue(&ms->sim.jobs))) {
		if (((struct sim_hdr *)m->data)->job_type == SIM_JOB_RUN_GSM_ALGO)
			break;
		msgb_free(m);
	}
	sim_answer(m, NULL, 0);
	assert(sent[AUTH_RESP] == 1);
}

/* A card without the packet service's files is not written, and the phone attaches all the same. */
static void t_sim_without(void) {
	reader(false);
	cell(1, 1, 1);
	assert((last[ATT_REQ][5] & 0xf0) == 0x70);
	ATTACH_ACCEPT();
	assert(app_data.modem_state == MODEM_ST_ATTACHED);
	cell(1, 1, 2);
	RAU_ACCEPT(0, 2);
	osmo_l23_gprs_sim_forget_key(ms);
	osmo_l23_gprs_sim_removed(ms);
	assert(llist_empty(&ms->sim.jobs));
	assert(!ms->subscr.gprs.rai_valid);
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
	assert(sent[PDP_REQ] == ARRAY_SIZE(pause) + 1); /* LLC waits for the accept */
	GMM(8, 9, 0x00, 0x26, 0x62, 0xf2, 0x20, 0, 1, 1);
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

/* A context whose address the interface does not take: the phone ends it. */
static void deactivating(void) {
	addr_result = -1;
	attach();
	ATTACH_ACCEPT();
	PDP_ACCEPT(3);
	addr_result = 0;
	assert(!up && sent[DEACT_REQ] == 1 && last[DEACT_REQ][0] == 0x0a);
}

static void t_deactivate_repeated(void) {
	deactivating();
	for (unsigned i = 1; i < 5; i++) {
		assert(sent[DEACT_REQ] == i);
		wait_s(7);
		assert(sent[DEACT_REQ] == i);
		wait_s(1);
	}
	assert(sent[DEACT_REQ] == 5);
	wait_s(29);
	assert(sent[DEACT_REQ] == 5 && sent[PDP_REQ] == 2);
	PDP_ACCEPT(3);
	assert(up && ip() == 1);
}

static void t_deactivate_answered(void) {
	deactivating();
	wait_s(8);
	assert(sent[DEACT_REQ] == 2);
	GMM(0x8a, 0x55, 97); /* no answer to it */
	GMM(0x8a, 0x47);
	GMM(0x8a, 0x47);
	wait_s(50);
	assert(sent[DEACT_REQ] == 2 && !up);
	wait_s(10);
	PDP_ACCEPT(3);
	assert(up);
	GMM(0x8a, 0x47); /* nothing was asked */
	assert(up && ip() == 1);
}

static void t_deactivate_status(void) {
	deactivating();
	GMM(0x8a, 0x55, 98); /* not in the network's state */
	wait_s(50);
	assert(sent[DEACT_REQ] == 1);
}

static void t_deactivate_unknown(void) {
	deactivating();
	GMM(0x8a, 0x55, 81);
	wait_s(50);
	assert(sent[DEACT_REQ] == 1);
}

static void t_deactivate_both(void) {
	deactivating();
	GMM(0x8a, 0x46, 36);
	assert(sent[DEACT_ACC] == 1);
	wait_s(50);
	assert(sent[DEACT_REQ] == 1);
}

static void t_deactivate_detached(void) {
	deactivating();
	GMM(8, 5, 0x02, 0x25, 10); /* detach, attach again not required, implicitly detached */
	wait_s(50);
	assert(sent[DEACT_REQ] == 1);
}

/* MODIFY PDP CONTEXT REQUEST: radio priority 2, the SAPI, a quality of 3 octets */
#define PDP_MODIFY(sapi, ...) GMM(0x8a, 0x48, 2, sapi, 3, 0x0b, 0x92, 0x1f, ##__VA_ARGS__)

static void t_modify(void) {
	online();
	PDP_MODIFY(5);
	assert(sent[MOD_ACC] == 1 && last_len[MOD_ACC] == 2 && last[MOD_ACC][0] == 0x0a);
	assert(up && ip() == 1 && (last_frame[0] & 15) == 5);
	const uint8_t d[] = {0x66, 0, 0, 1, 0x45, 1, 2, 3};
	ui(5, d, sizeof(d));
	assert(received == 1 && packet_len == 4);
	PDP_MODIFY(5); /* repeated */
	assert(sent[MOD_ACC] == 2 && up && ip() == 1);
	GMM(0x8a, 0x46, 36);
	assert(!up && sent[DEACT_ACC] == 1);
}

static void t_modify_address(void) {
	online();
	unsigned before = addresses;
	PDP_MODIFY(3, 0x2b, 6, 1, 0x21, 10, 0, 0, 5); /* the same */
	assert(addresses == before);
	PDP_MODIFY(3, 0x2b, 6, 1, 0x21, 10, 0, 0, 9);
	assert(sent[MOD_ACC] == 2 && up && addresses == before + 1);
	assert(address.u.sin.sin_addr.s_addr == htonl(0x0a000009));
}

static void t_modify_wrong(void) {
	online();
	GMM(0x8a, 0x48);
	GMM(0x8a, 0x48, 2, 5, 3, 0x0b);
	GMM(0x8a, 0x48, 2, 5, 3, 0x0b, 0x92, 0x1f, 0x2b, 6, 1);
	assert(sent[SM_STATUS] == 3 && last[SM_STATUS][2] == 96 && !sent[MOD_ACC]);
	assert(up && ip() == 1 && (last_frame[0] & 15) == 3);
	PDP_MODIFY(7); /* SMS's */
	assert(!sent[MOD_ACC] && !up && sent[DEACT_REQ] == 1 && last[DEACT_REQ][2] == 37);
	PDP_MODIFY(5); /* the end goes on */
	assert(!sent[MOD_ACC] && sent[SM_STATUS] == 3);
	wait_s(8);
	assert(sent[DEACT_REQ] == 2);
}

static void t_modify_early(void) {
	attach();
	ATTACH_ACCEPT();
	PDP_MODIFY(5);
	assert(sent[SM_STATUS] == 1 && last[SM_STATUS][2] == 98 && !sent[MOD_ACC]);
	PDP_ACCEPT(3);
	assert(up && ip() == 1 && (last_frame[0] & 15) == 3);
}

/* The IE id of the activation request; its length octet follows. */
static const uint8_t *request_ie(uint8_t id) {
	static const uint8_t *const m = last[PDP_REQ];
	unsigned i = 4 + 1 + m[4] /* QoS */;

	i += 1 + m[i]; /* the address */
	while (i + 1 < last_len[PDP_REQ] && m[i] != id)
		i += 2 + m[i + 1];
	return i + 1 < last_len[PDP_REQ] ? m + i + 1 : NULL;
}

static const uint8_t dns_question[] = {
        0x80, 0x21, 16, 1, 1, 0, 16, 129, 6, 0, 0, 0, 0, 131, 6, 0, 0, 0, 0};

static void t_apn_default(void) {
	const uint8_t *ie;

	attach();
	ATTACH_ACCEPT();
	ie = request_ie(0x28);
	assert(ie && ie[0] == ie[1] + 1 && ie[1] == strlen(apn->cfg.name) &&
	       !memcmp(ie + 2, apn->cfg.name, ie[1]));
	ie = request_ie(0x27);
	assert(ie && ie[0] == 1 + sizeof(dns_question) && ie[1] == 0x80 &&
	       !memcmp(ie + 2, dns_question, sizeof(dns_question)));
}

static const struct l23_apn mts = {"internet.mts.ru", "mts", "secret"};

static void own_name(void) {
	static const uint8_t labels[] = "\010internet\003mts\002ru";
	static const uint8_t pap[] = "\xc0\x23\017\001\001\000\017\003mts\006secret";
	const uint8_t *ie = request_ie(0x28);

	assert(ie && ie[0] == sizeof(labels) - 1 && !memcmp(ie + 1, labels, ie[0]));
	ie = request_ie(0x27);
	assert(ie && ie[0] == 1 + sizeof(pap) - 1 + sizeof(dns_question) && ie[1] == 0x80);
	assert(!memcmp(ie + 2, pap, sizeof(pap) - 1));
	assert(!memcmp(ie + 2 + sizeof(pap) - 1, dns_question, sizeof(dns_question)));
}

static void t_apn_own(void) {
	assert(osmo_l23_apn_set(&mts) == 0); /* before the stack runs */
	attach();
	ATTACH_ACCEPT();
	own_name();
	PDP_ACCEPT(3);
	assert(up);
}

/* In a running session: it ends, and the next one waits until the network knows. */
static void t_apn_change(void) {
	online();
	unsigned asked = sent[PDP_REQ], configured = (unsigned)strlen(apn->cfg.name);

	assert(osmo_l23_apn_set(&mts) == 0);
	osmo_l23_gprs_apn_changed(ms);
	assert(!up && sent[DEACT_REQ] == 1 && last[DEACT_REQ][2] == 36);
	wait_s(5);
	assert(sent[PDP_REQ] == asked);
	GMM(0x8a, 0x47);
	wait_s(1);
	assert(sent[PDP_REQ] == asked + 1);
	own_name();
	/* Another change before the network answers, back to the configuration's */
	assert(osmo_l23_apn_set(NULL) == 0);
	osmo_l23_gprs_apn_changed(ms);
	assert(sent[DEACT_REQ] == 2);
	wait_s(41); /* never answered */
	assert(sent[DEACT_REQ] == 6 && sent[PDP_REQ] == asked + 2);
	assert(request_ie(0x28)[1] == configured && request_ie(0x27)[0] == 1 + sizeof(dns_question));
	PDP_ACCEPT(3);
	assert(up && ip());
	wait_s(3600);
	assert(up && sent[PDP_REQ] == asked + 2);
}

/* The network refused the last access point for good; another one is asked for at once. */
static void t_apn_unblocks(void) {
	attach();
	ATTACH_ACCEPT();
	GMM(0x8a, 0x43, 27);
	wait_s(7200);
	assert(sent[PDP_REQ] == 1);
	assert(osmo_l23_apn_set(&mts) == 0);
	osmo_l23_gprs_apn_changed(ms);
	assert(sent[PDP_REQ] == 2 && sent[DEACT_REQ] == 0);
	own_name();
	PDP_ACCEPT(3);
	assert(up);
}

static void t_apn_names(void) {
	static const char *const wrong[] = {"", ".", "a..b", ".a", "a.", "a b", "a_b", "\xd0\xb0",
	        "0123456789012345678901234567890123456789012345678901234567890123"};

	for (unsigned i = 0; i < ARRAY_SIZE(wrong); i++) {
		struct l23_apn a = {.user = ""};

		memcpy(a.name, wrong[i], strnlen(wrong[i], sizeof(a.name)));
		assert(osmo_l23_apn_set(&a) == -EINVAL);
	}
	struct l23_apn longest;

	memset(&longest, 'a', sizeof(longest));
	longest.name[63] = longest.user[47] = longest.password[47] = '\0';
	assert(osmo_l23_apn_set(&longest) == 0);
	attach();
	ATTACH_ACCEPT();
	assert(request_ie(0x28)[0] == 64 && request_ie(0x27)[0] == 1 + 3 + 6 + 94 + 19);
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
	{"cell_update", t_cell_update}, {"area", t_area}, {"area_attaching", t_area_attaching},
	{"area_updating", t_area_updating}, {"area_refused", t_area_refused}, {"area_busy", t_area_busy},
	{"suspended", t_suspended},
	{"periodic", t_periodic}, {"new_cell_retry", t_new_cell_retry}, {"combined", t_combined},
	{"combined_moved", t_combined_moved}, {"combined_partial", t_combined_partial},
	{"combined_refused", t_combined_refused}, {"combined_unanswered", t_combined_unanswered},
	{"combined_lost", t_combined_lost}, {"combined_detach", t_combined_detach},
	{"si13_late", t_si13_late}, {"mode_change", t_mode_change}, {"request_ies", t_request_ies},
	{"equivalent", t_equivalent}, {"sim_identity", t_sim_identity}, {"sim_key", t_sim_key},
	{"sim_without", t_sim_without},
	{"auth_reject", t_auth_reject}, {"pdp_request", t_pdp_request},
	{"pdp_unanswered", t_pdp_unanswered}, {"pdp_refused", t_pdp_refused},
	{"pdp_deactivated", t_pdp_deactivated}, {"pdp_sapi", t_pdp_sapi},
	{"pdp_address", t_pdp_address}, {"deactivate_repeated", t_deactivate_repeated},
	{"deactivate_answered", t_deactivate_answered}, {"deactivate_status", t_deactivate_status},
	{"deactivate_unknown", t_deactivate_unknown}, {"deactivate_both", t_deactivate_both},
	{"deactivate_detached", t_deactivate_detached}, {"apn_default", t_apn_default},
	{"apn_own", t_apn_own}, {"apn_change", t_apn_change}, {"apn_unblocks", t_apn_unblocks},
	{"apn_names", t_apn_names}, {"modify", t_modify},
	{"modify_address", t_modify_address}, {"modify_wrong", t_modify_wrong},
	{"modify_early", t_modify_early},
	{"sm_messages", t_sm_messages},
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
	INIT_LLIST_HEAD(&ms->mmlayer.mm_conn);
	llist_add(&ms->entity, &ms_list);
	ms->grr_fi = &grr;
	ms->subscr.ms = ms;
	ms->subscr.sim_valid = true;
	ms->subscr.gprs.ptmsi = GSM_RESERVED_TMSI;
	ms->subscr.gprs.ptmsi_sig = GSM_RESERVED_TMSI;
	ms->subscr.tmsi = GSM_RESERVED_TMSI;
	ms->rrlayer.state = GSM48_RR_ST_IDLE;
	ms->cellsel.state = GSM322_C3_CAMPED_NORMALLY;
	ms->cellsel.selected = true;
	ms->cellsel.sel_cgi.lai = (struct osmo_location_area_id){{.mcc = 262, .mnc = 1}, .lac = 1};
	ms->cellsel.sel_cgi.cell_identity = 1;
	ms->cellsel.sel_si.gprs.rac = 1;
	ms->cellsel.sel_si.gprs.nmo = 1;
	ms->cellsel.sel_si.gprs.supported = 1;
	ms->cellsel.sel_si.si13 = 1;
	osmo_l23_gprs_area_sim_attached(ms);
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
