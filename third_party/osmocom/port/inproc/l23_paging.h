/* SPDX-License-Identifier: MIT */
#pragma once

#include <string.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/gsm/gsm0502.h>
#include <siegsm/l23/osmo_l1ctl_inproc.h>

/* The phone's paging blocks on the selected cell: period, combined, block, extended. False
 * without the cell's paging configuration or an IMSI. */
static inline bool l23_paging_blocks(const struct osmocom_ms *ms, struct osmo_l1ctl_paging *p) {
	const struct gsm48_sysinfo *si = &ms->cellsel.sel_si;
	const char *imsi = ms->subscr.imsi;

	if (!si->si3 || si->ccch_conf > 1 || si->bs_ag_blks_res >= (si->ccch_conf ? 3 : 9) ||
	    si->pag_mf_periods < 2 || si->pag_mf_periods > 9)
		return false;

	size_t len = strnlen(imsi, sizeof(ms->subscr.imsi));
	if (len < 6 || len > 15 || len == sizeof(ms->subscr.imsi) || strspn(imsi, "0123456789") != len)
		return false;
	unsigned suffix = 0;
	for (size_t i = len - 3; i < len; i++)
		suffix = 10 * suffix + (imsi[i] - '0');
	unsigned blocks = si->ccch_conf ? 3 : 9;
	unsigned paging = blocks - si->bs_ag_blks_res;
	unsigned count = paging * si->pag_mf_periods;
	unsigned group = gsm0502_get_paging_group(suffix, 1, count);
	unsigned extended = (group + 2) % count;

	p->period = si->pag_mf_periods;
	p->combined = si->ccch_conf;
	p->block = group / paging * blocks + si->bs_ag_blks_res + group % paging;
	p->extended = extended / paging * blocks + si->bs_ag_blks_res + extended % paging;
	return true;
}

/* The blocks of the cell that is being read, not of a neighbour or of a cell just looked at. */
static inline bool l23_paging_here(const struct osmocom_ms *ms, struct osmo_l1ctl_paging *p) {
	const struct gsm322_cellsel *cs = &ms->cellsel;

	return cs->selected && !cs->neighbour && cs->arfcn == cs->sel_arfcn && l23_paging_blocks(ms, p);
}

/* How many multiframes lie between two of the blocks that count for the loss of the downlink. */
static inline unsigned l23_paging_period(const struct osmocom_ms *ms) {
	struct osmo_l1ctl_paging p;

	return l23_paging_here(ms, &p) ? p.period : 1;
}

/* Whether such a block starts at fn: the phone's own paging block, or without one the first CCCH
 * block of each multiframe. */
static inline bool l23_paging_starts(const struct osmocom_ms *ms, uint32_t fn) {
	static const uint8_t starts[] = {6, 12, 16, 22, 26, 32, 36, 42, 46};
	struct osmo_l1ctl_paging p;

	if (!l23_paging_here(ms, &p))
		return fn % 51 == starts[0];
	unsigned blocks = p.combined ? 3 : 9;
	return fn / 51 % p.period == p.block / blocks && fn % 51 == starts[p.block % blocks];
}

/* Only CCCH block zero overlaps SDCCH/8 CBCH. EL71 A0B1F288
 * places a possible extended page two paging blocks after the first.
 * Keep both positions free, even before a page mode change reaches RR.
 * The paging blocks are the CCCH blocks after the BS_AG_BLKS_RES ones the AGCH keeps (TS 45.002
 * 6.5.2, 7 table 5); block zero is then never one. Layer 1's DRX (D86) reads the own block and,
 * with extended paging, the one two paging blocks on: both as CCCH block numbers over the paging
 * period (multiframe * blocks + block). Camped normally in normal service, or camped in limited
 * service (without location updating the receive-only boots of D38 forbid the network and stay
 * on its cell, camped normally, traced on the S68): idle either way. */
static inline struct osmo_l1ctl_paging l23_paging(const struct osmocom_ms *ms, bool continuous) {
	const struct gsm322_cellsel *cs = &ms->cellsel;
	struct osmo_l1ctl_paging p = {0};

	bool normal = ms->mmlayer.substate == GSM48_MM_SST_NORMAL_SERVICE && cs->state == GSM322_C3_CAMPED_NORMALLY;
	bool limited = ms->mmlayer.substate == GSM48_MM_SST_LIMITED_SERVICE &&
	               (cs->state == GSM322_C3_CAMPED_NORMALLY || cs->state == GSM322_C7_CAMPED_ANY_CELL);

	if (continuous || !ms->subscr.sim_valid || ms->subscr.sim_pin_required ||
	    ms->mmlayer.state != GSM48_MM_ST_MM_IDLE || !(normal || limited) ||
	    !cs->selected || cs->neighbour || cs->sync_pending || !l23_paging_blocks(ms, &p))
		return p;

	p.arfcn = cs->sel_arfcn;
	unsigned blocks = p.combined ? 3 : 9;
	if (p.block % blocks == 0)
		p.protected_mf |= 1u << (p.block / blocks);
	if (p.extended % blocks == 0)
		p.protected_mf |= 1u << (p.extended / blocks);
	return p;
}

struct l23_paging_cache {
	struct osmo_l1ctl_paging last;
	bool refresh;
};

static inline void l23_publish_paging(struct l23_paging_cache *cache,
                                      struct osmo_l1ctl_paging p, osmo_l1ctl_paging_sink_t sink) {
	if (!cache->refresh && !memcmp(&p, &cache->last, sizeof(p)))
		return;
	if (!p.period && !cache->last.period) {
		cache->refresh = false;
		return;
	}
	if (!p.period)
		p.arfcn = cache->last.arfcn;
	if (!sink(&p)) {
		cache->last = p.period ? p : (struct osmo_l1ctl_paging){0};
		cache->refresh = false;
	}
}
