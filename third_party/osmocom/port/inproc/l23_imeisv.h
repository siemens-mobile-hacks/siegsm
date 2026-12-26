/* SPDX-License-Identifier: MIT */
#pragma once

#include <string.h>
#include <osmocom/bb/common/osmocom_data.h>

/* TS 23.003 6.2.2: the IMEI's 14 digits without its check digit, then two of the software version.
 * The configuration's "imei" line puts a single digit after all 15. */
static inline void l23_apply_software_version(struct osmocom_ms *ms, const char version[2]) {
	struct gsm_settings *set = &ms->settings;

	if (strlen(set->imei) != 15)
		return;
	memcpy(set->imeisv, set->imei, 14);
	memcpy(set->imeisv + 14, version, 2);
	set->imeisv[16] = '\0';
}
