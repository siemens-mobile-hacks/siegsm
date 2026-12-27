/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/settings.h>
#include <osmocom/bb/mobile/gsm322.h>

/* Monitor bands from EELITE 299, doc/hw/gsm-l1-calibration.md. */
static inline void l23_apply_bands(struct osmocom_ms *ms, uint16_t bands) {
	/* Mobile builds its frequency map and the cell selection's list from it
	 * before opening the transport. Only restrict capabilities here,
	 * preserving any narrower user settings. */
	ms->support.p_gsm &= !!(bands & 1u);
	ms->support.e_gsm &= !!(bands & 2u);
	ms->support.dcs &= !!(bands & 8u);
	ms->support.pcs &= !!(bands & 16u);
	ms->support.gsm_850 &= !!(bands & 32u);
	ms->settings.p_gsm &= ms->support.p_gsm;
	ms->settings.e_gsm &= ms->support.e_gsm;
	ms->settings.dcs &= ms->support.dcs;
	ms->settings.pcs &= ms->support.pcs;
	ms->settings.gsm_850 &= ms->support.gsm_850;
	gsm_settings_arfcn(ms);
	for (unsigned int i = 0; i <= 1023 + 299; i++)
		if (!(ms->settings.freq_map[i >> 3] & (1u << (i & 7))))
			ms->cellsel.list[i].flags &= ~GSM322_CS_FLAG_SUPPORT;
}
