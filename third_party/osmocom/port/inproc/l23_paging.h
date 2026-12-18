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
 * Keep both positions free, even before a page mode change reaches RR. */
static inline struct osmo_l1ctl_paging l23_paging(const struct osmocom_ms *ms, bool continuous) {
	const struct gsm322_cellsel *cs = &ms->cellsel;
	const struct gsm48_sysinfo *si = &cs->sel_si;
	const char *imsi = ms->subscr.imsi;
	struct osmo_l1ctl_paging p = {0};

	if (continuous || !ms->subscr.sim_valid || ms->subscr.sim_pin_required ||
	    ms->mmlayer.state != GSM48_MM_ST_MM_IDLE || ms->mmlayer.substate != GSM48_MM_SST_NORMAL_SERVICE ||
	    !cs->selected || cs->neighbour || cs->sync_pending || cs->state != GSM322_C3_CAMPED_NORMALLY ||
	    !si->si3 || si->ccch_conf > 1 || si->bs_ag_blks_res ||
	    si->pag_mf_periods < 2 || si->pag_mf_periods > 9)
		return p;

	size_t len = strnlen(imsi, sizeof(ms->subscr.imsi));
	if (len < 6 || len > 15 || len == sizeof(ms->subscr.imsi) || strspn(imsi, "0123456789") != len)
		return p;
	unsigned suffix = 0;
	for (size_t i = len - 3; i < len; i++)
		suffix = 10 * suffix + (imsi[i] - '0');
	unsigned blocks = si->ccch_conf ? 3 : 9;
	unsigned count = blocks * si->pag_mf_periods;
	unsigned group = gsm0502_get_paging_group(suffix, 1, count);
	unsigned extended = (group + 2) % count;

	p.arfcn = cs->sel_arfcn;
	p.period = si->pag_mf_periods;
	p.combined = si->ccch_conf;
	if (group % blocks == 0)
		p.protected_mf |= 1u << (group / blocks);
	if (extended % blocks == 0)
		p.protected_mf |= 1u << (extended / blocks);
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
