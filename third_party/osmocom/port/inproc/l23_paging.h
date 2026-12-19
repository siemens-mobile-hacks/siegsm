/* SPDX-License-Identifier: MIT */
#pragma once

#include <string.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/gsm/gsm0502.h>
#include <siegsm/l23/osmo_l1ctl_inproc.h>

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
	const struct gsm48_sysinfo *si = &cs->sel_si;
	const char *imsi = ms->subscr.imsi;
	struct osmo_l1ctl_paging p = {0};

	bool normal = ms->mmlayer.substate == GSM48_MM_SST_NORMAL_SERVICE && cs->state == GSM322_C3_CAMPED_NORMALLY;
	bool limited = ms->mmlayer.substate == GSM48_MM_SST_LIMITED_SERVICE &&
	               (cs->state == GSM322_C3_CAMPED_NORMALLY || cs->state == GSM322_C7_CAMPED_ANY_CELL);

	if (continuous || !ms->subscr.sim_valid || ms->subscr.sim_pin_required ||
	    ms->mmlayer.state != GSM48_MM_ST_MM_IDLE || !(normal || limited) ||
	    !cs->selected || cs->neighbour || cs->sync_pending ||
	    !si->si3 || si->ccch_conf > 1 || si->bs_ag_blks_res >= (si->ccch_conf ? 3 : 9) ||
	    si->pag_mf_periods < 2 || si->pag_mf_periods > 9)
		return p;

	size_t len = strnlen(imsi, sizeof(ms->subscr.imsi));
	if (len < 6 || len > 15 || len == sizeof(ms->subscr.imsi) || strspn(imsi, "0123456789") != len)
		return p;
	unsigned suffix = 0;
	for (size_t i = len - 3; i < len; i++)
		suffix = 10 * suffix + (imsi[i] - '0');
	unsigned blocks = si->ccch_conf ? 3 : 9;
	unsigned paging = blocks - si->bs_ag_blks_res;
	unsigned count = paging * si->pag_mf_periods;
	unsigned group = gsm0502_get_paging_group(suffix, 1, count);
	unsigned extended = (group + 2) % count;
	unsigned own_block = group / paging * blocks + si->bs_ag_blks_res + group % paging;
	unsigned extended_block = extended / paging * blocks + si->bs_ag_blks_res + extended % paging;

	p.arfcn = cs->sel_arfcn;
	p.period = si->pag_mf_periods;
	p.combined = si->ccch_conf;
	p.block = own_block;
	p.extended = extended_block;
	if (own_block % blocks == 0)
		p.protected_mf |= 1u << (own_block / blocks);
	if (extended_block % blocks == 0)
		p.protected_mf |= 1u << (extended_block / blocks);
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
