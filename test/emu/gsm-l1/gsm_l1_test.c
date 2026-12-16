/* SPDX-License-Identifier: MIT */
/*
 * GSM layer 1 (platform/gsm-l1) on the emulator's built-in cell, through its interface: a power
 * scan, the FCCH/SCH search, BCCH and CCCH blocks, an access burst and the Immediate Assignment
 * it earns, and a LAPDm SABM answered on the SDCCH (test/emu/gsm-l1/run.py).
 */
#include <string.h>

#include <board.h>
#include <hal/dsp.h>
#include <hal/os.h>
#include <hal/wdt.h>

#include <platform/gsm_l1.h>

#include "../../../platform/gsm-l1/l1_internal.h"

#include "tap.h"

#define CELL_BAND  GSM_L1_BAND_DCS1800
#define CELL_ARFCN 512u
#define RA         0x0Du

/* GSM 04.08 message types on the BCCH and the downlink CCCH, and LAPDm control fields. */
#define MT_SI1              0x19u
#define MT_SI2              0x1Au
#define MT_SI3              0x1Bu
#define MT_SI4              0x1Cu
#define MT_IMM_ASS           0x3Fu
#define LAPDM_CONTROL_SABM  0x3Fu /* SABM with the P bit, as the stock sends it (T-EL71-IDLE 8.4 s) */
#define LAPDM_UA_MASK        0xEFu
#define LAPDM_UA             0x63u
#define GSM_PADDING         0x2Bu

static struct {
	/* the power scan */
	unsigned int pm_channels;
	struct gsm_l1_meas best;
	bool pm_done;
	/* FBSB */
	struct gsm_l1_msg fbsb;
	bool fbsb_done;
	/* blocks */
	unsigned int si_seen; /* bit n: SI n */
	unsigned int bcch_ok, bcch_bad, ccch_ok, ccch_bad, sdcch_ok;
	struct {
		bool valid;
		uint8_t ra;
		uint8_t t1, t2, t3; /* the request reference's frame number */
	} ia;
	/* the SDCCH */
	bool ua, data_conf;
	uint8_t ua_control;
	struct gsm_l1_msg rach_conf;
	struct gsm_l1_msg last;
} t;

static void on_ind(void *ctx, const struct gsm_l1_msg *m) {
	(void)ctx;
	t.last = *m;
	switch (m->type) {
		case GSM_L1_PM_IND:
			for (unsigned int i = 0; i < m->pm_ind.n; i++) {
				const struct gsm_l1_meas *meas = &m->pm_ind.m[i];

				t.pm_channels++;
				if (meas->rxlev > t.best.rxlev)
					t.best = *meas;
			}
			if (m->flags & GSM_L1_F_LAST)
				t.pm_done = true;
			break;
		case GSM_L1_FBSB_CONF:
			t.fbsb = *m;
			t.fbsb_done = true;
			break;
		case GSM_L1_RACH_CONF:
			t.rach_conf = *m;
			break;
		case GSM_L1_DATA_CONF:
			t.data_conf = true;
			break;
		case GSM_L1_DATA_IND: {
			const uint8_t *b = m->data_ind.block;
			uint8_t mt = b[2];

			if (m->data_ind.chan_nr == GSM_L1_CHAN_BCCH) {
				if (m->data_ind.fire_crc != GSM_L1_CRC_OK)
					t.bcch_bad++;
				else
					t.bcch_ok++;
				if (mt == MT_SI1)
					t.si_seen |= 1u << 1;
				else if (mt == MT_SI2)
					t.si_seen |= 1u << 2;
				else if (mt == MT_SI3)
					t.si_seen |= 1u << 3;
				else if (mt == MT_SI4)
					t.si_seen |= 1u << 4;
			} else if (m->data_ind.chan_nr == GSM_L1_CHAN_CCCH) {
				if (m->data_ind.fire_crc != GSM_L1_CRC_OK)
					t.ccch_bad++;
				else
					t.ccch_ok++;
				if (mt == MT_IMM_ASS) {
					/* After the channel description (bytes 4-6): RA, then the frame
					 * number as T1' (5 bits) T3 (6) T2 (5). */
					uint16_t ref = (uint16_t)(b[8] << 8) | b[9];

					t.ia.valid = true;
					t.ia.ra = b[7];
					t.ia.t1 = ref >> 11;
					t.ia.t3 = (ref >> 5) & 0x3Fu;
					t.ia.t2 = ref & 0x1Fu;
				}
			} else if (m->data_ind.chan_nr == GSM_L1_CHAN_SDCCH4(0)) {
				if (m->data_ind.fire_crc == GSM_L1_CRC_OK)
					t.sdcch_ok++;
				if ((b[1] & LAPDM_UA_MASK) == LAPDM_UA) {
					t.ua = true;
					t.ua_control = b[1];
				}
			}
			break;
		}
		default:
			break;
	}
}

/* Runs the layer 1 until pred() holds; false on a timeout. */
static bool wait_until(bool (*pred)(void), uint32_t timeout_ms) {
	uint64_t deadline = hal_time_us() + (uint64_t)timeout_ms * 1000u;

	while (!pred()) {
		if (hal_time_us() >= deadline)
			return false;
		(void)gsm_l1_work(100);
		hal_pmic_wdt_poll();
	}
	return true;
}

#ifndef L1_TEST_NO_SCAN
static bool pm_done(void) { return t.pm_done; }
#endif
static bool fbsb_done(void) { return t.fbsb_done; }
static bool si3_si4(void) { return (t.si_seen & ((1u << 3) | (1u << 4))) == ((1u << 3) | (1u << 4)); }
static bool paging(void) { return t.ccch_ok >= 3; }
static bool ia_arrived(void) { return t.ia.valid; }
static bool ua_arrived(void) { return t.ua && t.data_conf; }

static bool request(uint8_t type, void (*fill)(struct gsm_l1_msg *)) {
	struct gsm_l1_msg m;

	memset(&m, 0, sizeof(m));
	m.type = type;
	if (fill)
		fill(&m);
	return gsm_l1_request(&m) == 0;
}

#ifndef L1_TEST_NO_SCAN
static void fill_pm(struct gsm_l1_msg *m) {
	m->pm_req.band = GSM_L1_BAND_ANY;
}
static void fill_pm_dcs(struct gsm_l1_msg *m) {
	m->pm_req.band = CELL_BAND;
	m->pm_req.from = 512;
	m->pm_req.to = 532;
}
#endif
static void fill_fbsb(struct gsm_l1_msg *m) {
	m->fbsb_req.cell.band = CELL_BAND;
	m->fbsb_req.cell.arfcn = CELL_ARFCN;
	m->fbsb_req.ccch_mode = GSM_L1_CCCH_COMBINED;
}
static void fill_ccch(struct gsm_l1_msg *m) {
	m->ccch_mode.mode = GSM_L1_CCCH_COMBINED;
}
static void fill_rach(struct gsm_l1_msg *m) {
	m->rach_req.ra = RA;
	m->rach_req.offset = 2;
	m->rach_req.combined = 1;
}
static void fill_dm(struct gsm_l1_msg *m) {
	m->dm_est.chan_nr = GSM_L1_CHAN_SDCCH4(0);
	m->dm_est.tsc = 0;
}
static void fill_sabm(struct gsm_l1_msg *m) {
	m->data_req.chan_nr = GSM_L1_CHAN_SDCCH4(0);
	m->data_req.link_id = 0;
	memset(m->data_req.block, GSM_PADDING, GSM_L1_BLOCK_BYTES);
	m->data_req.block[0] = 0x03; /* SAPI 0 on the uplink SDCCH */
	m->data_req.block[1] = LAPDM_CONTROL_SABM;
	m->data_req.block[2] = 0x01; /* length 0, EL */
}
static void fill_neigh(struct gsm_l1_msg *m) {
	static const uint16_t arfcns[] = {20, 30, 40};

	m->neigh_pm_req.n = 3;
	for (unsigned int i = 0; i < 3; i++) {
		m->neigh_pm_req.n_cells[i].c.band = GSM_L1_BAND_GSM900;
		m->neigh_pm_req.n_cells[i].c.arfcn = arfcns[i];
		m->neigh_pm_req.n_cells[i].tn = 0;
	}
}

static void fill_rel(struct gsm_l1_msg *m) {
	m->dm_rel.chan_nr = GSM_L1_CHAN_SDCCH4(0);
}

HALTEST_SUITE(gsm_l1) {
	memset(&t, 0, sizeof(t));
	if (!tap_ok(gsm_l1_start(on_ind, NULL) == 0, "gsm_l1_start: session up"))
		return;

	/* A band-limited scan, then every band. */
#ifndef L1_TEST_NO_SCAN
	if (!tap_ok(request(GSM_L1_PM_REQ, fill_pm_dcs), "power scan of DCS1800 512-532 requested"))
		return;
	bool scanned = wait_until(pm_done, 20000);
	if (!tap_ok(scanned, "band-limited scan reports")) {
		tap_diag("scheduler: mode %u, frames %lu, scan_at %u, collected %u, mon words %04x %04x %04x %04x",
		         (unsigned)l1.mode, (unsigned long)l1.frames, l1.scan_at, t.pm_channels,
		         hal_dsp_shared_get(192), hal_dsp_shared_get(196), hal_dsp_shared_get(197),
		         hal_dsp_shared_get(198));
		return;
	}
	tap_diag("DCS1800 512-532: %u channels, best %u/%u at %u", t.pm_channels, t.best.c.band,
	         t.best.c.arfcn, t.best.rxlev);
	if (!tap_ok(t.pm_channels == 21, "21 channels measured in the band-limited scan (%u)",
	            t.pm_channels))
		return;
	tap_ok(t.best.c.band == CELL_BAND && t.best.c.arfcn == CELL_ARFCN,
	       "the strongest of them is the cell, DCS1800 ARFCN 512");
	tap_ok(t.best.rxlev > 30, "its level is a signal (%u)", t.best.rxlev);

	memset(&t.best, 0, sizeof(t.best));
	t.pm_channels = 0;
	t.pm_done = false;
	if (!tap_ok(request(GSM_L1_PM_REQ, fill_pm), "power scan of all bands requested"))
		return;
	if (!tap_ok(wait_until(pm_done, 60000), "scan of all bands reports"))
		return;
	tap_diag("all bands: %u channels, best %u/%u at %u", t.pm_channels, t.best.c.band,
	         t.best.c.arfcn, t.best.rxlev);
	if (!tap_ok(t.pm_channels == 971, "all 971 channels measured (%u)", t.pm_channels))
		return;
	tap_ok(t.best.c.band == CELL_BAND && t.best.c.arfcn == CELL_ARFCN,
	       "the strongest of all is DCS1800 ARFCN 512");
#else
	tap_skip("scans", "L1_TEST_NO_SCAN");
#endif

	/* The cell. */
	if (!tap_ok(request(GSM_L1_FBSB_REQ, fill_fbsb), "FBSB on DCS1800 ARFCN 512 requested"))
		return;
	if (!tap_ok(wait_until(fbsb_done, 20000), "FBSB_CONF within 20 s"))
		return;
	tap_diag("FBSB: result %u, BSIC %u, frame number %lu, frequency %d", t.fbsb.fbsb_conf.result,
	         t.fbsb.fbsb_conf.bsic, (unsigned long)t.fbsb.fbsb_conf.fn,
	         t.fbsb.fbsb_conf.freq_err);
	for (unsigned int i = 0;; i++) {
		struct gsm_l1_fbsb_trace tr;

		if (!gsm_l1_fbsb_trace(i, &tr))
			break;
		tap_diag("FBSB attempt %u: FCCH start %u, cut %u at %u%s, SCH waited %u frames, "
		         "%u reads, result %04X %04X %04X %04X, position %d, outcome %u",
		         i, tr.start, tr.tick, tr.counter, tr.late ? " (late)" : "", tr.count,
		         tr.reads, tr.result[0], tr.result[1], tr.result[2], tr.result[3],
		         tr.position, tr.outcome);
	}
	if (!tap_ok(t.fbsb.fbsb_conf.result == GSM_L1_FBSB_OK, "the cell found (result %u)",
	            t.fbsb.fbsb_conf.result))
		return;
	tap_eq_u32("BSIC 0", 0, t.fbsb.fbsb_conf.bsic);
	uint32_t t3 = t.fbsb.fbsb_conf.fn % 51u;
	tap_ok(t3 >= 2u && t3 <= 45u && (t3 - 2u) % 10u < 4u,
	       "a frame right after an SCH burst (T3 %lu)", (unsigned long)t3);

	/* The neighbours the BA list names: three empty GSM900 channels, measured in the free
	 * frames as the stock's idle mode does. */
	if (!tap_ok(request(GSM_L1_NEIGH_PM_REQ, fill_neigh), "neighbour measurement requested"))
		return;

	/* BCCH and CCCH. */
	bool si = wait_until(si3_si4, 20000);
	tap_diag("BCCH blocks: %u ok, %u flagged; SI seen %u; last indication type %u chan %02x crc %u fn %lu block"
	         " %02x %02x %02x %02x %02x %02x", t.bcch_ok, t.bcch_bad, t.si_seen, t.last.type,
	         t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.chan_nr : 0,
	         t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.fire_crc : 0,
	         (unsigned long)(t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.fn : 0),
	         t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.block[0] : 0,
	         t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.block[1] : 0,
	         t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.block[2] : 0,
	         t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.block[3] : 0,
	         t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.block[4] : 0,
	         t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.block[5] : 0);
	if (!tap_ok(si, "SI3 and SI4 read on the BCCH (SI seen %u)", t.si_seen))
		return;
	tap_ok(t.bcch_bad == 0 && t.bcch_ok >= 2, "every BCCH block passed (%u)", t.bcch_ok);
	(void)request(GSM_L1_CCCH_MODE_REQ, fill_ccch);
	if (!tap_ok(wait_until(paging, 20000), "three paging blocks read (%u ok, %u flagged)",
	            t.ccch_ok, t.ccch_bad))
		return;
	tap_ok(t.ccch_bad == 0, "every CCCH block passed");

	/* The access burst and its assignment. */
	if (!tap_ok(request(GSM_L1_RACH_REQ, fill_rach), "RACH requested"))
		return;
	bool assigned = wait_until(ia_arrived, 20000);
	tap_diag("RACH: conf %s fn %lu (T3 %lu), ccch blocks %u ok %u flagged, last type %u chan %02x fn %lu",
	         t.rach_conf.type == GSM_L1_RACH_CONF ? "yes" : "no", (unsigned long)t.rach_conf.rach_conf.fn,
	         (unsigned long)(t.rach_conf.rach_conf.fn % 51u), t.ccch_ok, t.ccch_bad, t.last.type,
	         t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.chan_nr : 0,
	         (unsigned long)(t.last.type == GSM_L1_DATA_IND ? t.last.data_ind.fn : 0));
	if (!tap_ok(assigned, "an Immediate Assignment on the CCCH"))
		return;
	uint32_t fn = t.rach_conf.rach_conf.fn;
	/* The request reference's frame: T1' = T1 mod 32, T3, T2. */
	uint32_t t1p = (fn / (51u * 26u)) & 0x1Fu, t3r = fn % 51u, t2r = fn % 26u;
	tap_diag("RACH in frame %lu (T1' %lu T3 %lu T2 %lu): IA for RA %02x, reference T1' %u T3 %u T2 %u",
	         (unsigned long)fn, (unsigned long)t1p, (unsigned long)t3r, (unsigned long)t2r,
	         t.ia.ra, t.ia.t1, t.ia.t3, t.ia.t2);
	tap_ok(t.ia.ra == RA, "the assignment answers our RA (%02x)", t.ia.ra);
	tap_ok(t.ia.t1 == t1p && t.ia.t3 == t3r && t.ia.t2 == t2r,
	       "and names the frame of our burst");

	/* The SDCCH: SABM, and the network's UA. */
	if (!tap_ok(request(GSM_L1_DM_EST_REQ, fill_dm), "SDCCH/4 sub-channel 0 established"))
		return;
	if (!tap_ok(request(GSM_L1_DATA_REQ, fill_sabm), "SABM queued"))
		return;
	if (!tap_ok(wait_until(ua_arrived, 20000), "the UA on the SDCCH (%u blocks ok)", t.sdcch_ok)) {
		/* Diagnostic: the same block again, twice. */
		for (unsigned int again = 0; again < 2; again++) {
			t.ua = false;
			request(GSM_L1_DATA_REQ, fill_sabm);
			bool got = wait_until(ua_arrived, 8000);
			tap_diag("SABM again %u: UA %s (%u blocks ok)", again + 1u, got ? "yes" : "no", t.sdcch_ok);
		}
		return;
	}
	tap_diag("SDCCH blocks: %u ok, UA control %02x", t.sdcch_ok, t.ua_control);
	tap_ok(t.sdcch_ok >= 1, "SDCCH blocks decoded (%u)", t.sdcch_ok);

	t.si_seen = 0;
	t.ccch_ok = 0;
	if (tap_ok(request(GSM_L1_DM_REL_REQ, fill_rel), "SDCCH release requested")) {
		tap_ok(wait_until(si3_si4, 20000), "SI3 and SI4 received after release");
		tap_ok(wait_until(paging, 20000), "paging resumes after release");
	}
	gsm_l1_stop();
	tap_ok(true, "gsm_l1_stop");
}
