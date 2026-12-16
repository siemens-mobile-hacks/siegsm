/* SPDX-License-Identifier: MIT */
#pragma once

#include <osmocom/bb/common/ms.h>
#include <osmocom/gprs/rlcmac/csn1_defs.h>
#include <osmocom/gsm/gsm_utils.h>

int osmo_l23_packet_capability(MS_RA_capability_value_t *cap);

/* TS 44.060 11.2.16. One long-form entry fits the 23-byte request.
 * Use the same GPRS class and A5 support as the GMM attach. */
static inline int l23_packet_capability(const struct osmocom_ms *ms, MS_RA_capability_value_t *cap) {
	enum gsm_band band;
	if (!ms || !ms->cellsel.selected || gsm_arfcn2band_rc(ms->cellsel.sel_arfcn, &band))
		return 0;
	uint8_t power, tech;
	switch (band) {
	case GSM_BAND_900:
		tech = ms->settings.e_gsm ? AccTech_GSME : AccTech_GSMP;
		power = ms->settings.class_900;
		break;
	case GSM_BAND_850:
		tech = AccTech_GSM850;
		power = ms->settings.class_850;
		break;
	case GSM_BAND_1800:
		tech = AccTech_GSM1800;
		power = ms->settings.class_dcs;
		break;
	case GSM_BAND_1900:
		tech = AccTech_GSM1900;
		power = ms->settings.class_pcs;
		break;
	default:
		return 0;
	}
	if (!power || power > 7)
		return 0;
	*cap = (MS_RA_capability_value_t){
	        .IndexOfAccTech = tech,
	        .u.Content = {.RF_Power_Capability = power, .Exist_A5_bits = 1, .A5_bits = ms->settings.a5_1 ? 0x40 : 0,
	                .ES_IND = 1, .Revision_Level_Indicator = 1, .Exist_Multislot_capability = 1,
	                .Multislot_capability = {.Exist_GPRS_multislot_class = 1, .GPRS_multislot_class = 1}}};
	return 1;
}
