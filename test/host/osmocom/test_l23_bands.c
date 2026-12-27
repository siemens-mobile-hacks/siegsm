/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <osmocom/gsm/gsm48_ie.h>
#include "gsm48_rr.c"
#include "l23_bands.h"
#include "l23_imeisv.h"
#include <osmocom/bb/common/l23_app.h>

const struct l23_app_info l23_app_info = {0};

static struct osmocom_ms ms;

static int enabled(unsigned int index) {
	return !!(ms.settings.freq_map[index >> 3] & (1u << (index & 7)));
}

/* Compare the actual RR encoders with the scan map. Classmark 3
 * represents E-GSM and P-GSM together by setting the E-GSM bit. */
static void check_classmark(void) {
	struct gsm48_classmark2 cm2 = {0};
	struct gsm48_classmark3 cm3 = {0};
	uint8_t bytes[32] = {0}, len;
	assert(!gsm48_rr_enc_cm2(&ms, &cm2, 1));
	assert(cm2.fc == enabled(975));
	assert(!gsm48_rr_enc_cm3(&ms, bytes, &len));
	assert(len && len <= 12);
	assert(!gsm48_decode_classmark3(&cm3, bytes, len));
	unsigned low = enabled(975) ? 2 : enabled(1);
	assert(cm3.mult_band_supp == (low | (enabled(512) ? 4 : 0)));
	assert(cm3.gsm_850_assoc_radio_cap.present == enabled(128));
	assert(cm3.gsm_1900_assoc_radio_cap.present == enabled(1024));
	if (enabled(128))
		assert(cm3.gsm_850_assoc_radio_cap.value == ms.settings.class_850);
	if (enabled(1024))
		assert(cm3.gsm_1900_assoc_radio_cap.value == ms.settings.class_pcs);
}

int main(void) {
	ms.settings.class_850 = ms.settings.class_900 = 4;
	ms.settings.class_pcs = ms.settings.class_dcs = 1;
	for (unsigned int mask = 0; mask < 64; mask++) {
		ms.support.p_gsm = ms.support.e_gsm = ms.support.gsm_850 = 1;
		ms.support.dcs = ms.support.pcs = 1;
		ms.settings.p_gsm = ms.settings.e_gsm = ms.settings.gsm_850 = 1;
		ms.settings.dcs = ms.settings.pcs = 1;
		for (unsigned int i = 0; i <= 1023 + 299; i++)
			ms.cellsel.list[i].flags = GSM322_CS_FLAG_SUPPORT;
		l23_apply_bands(&ms, mask);
		for (unsigned int i = 0; i <= 1023 + 299; i++)
			assert(!!(ms.cellsel.list[i].flags & GSM322_CS_FLAG_SUPPORT) == enabled(i));
		check_classmark();
		assert(enabled(1) == !!(mask & 1) && enabled(124) == enabled(1));
		assert(enabled(0) == !!(mask & 2) && enabled(975) == enabled(0));
		assert(enabled(512) == !!(mask & 8) && enabled(885) == enabled(512));
		assert(enabled(1024) == !!(mask & 16) && enabled(1322) == enabled(1024));
		assert(enabled(128) == !!(mask & 32) && enabled(251) == enabled(128));
	}
	strcpy(ms.settings.imei, "359000000000897");
	strcpy(ms.settings.imeisv, "3590000000008970");
	l23_apply_software_version(&ms, "01");
	assert(!strcmp(ms.settings.imeisv, "3590000000008901"));

	ms.settings.dcs = 0;
	l23_apply_bands(&ms, 0x3b);
	assert(!enabled(512) && ms.support.dcs);
	check_classmark();

	/* What a phone without calibrated bands scans with the settings' defaults. */
	static struct osmocom_ms fresh;
	gsm_support_init(&fresh);
	gsm_settings_init(&fresh);
	assert(fresh.settings.pcs && !fresh.settings.gsm_850);
	memcpy(&ms, &fresh, sizeof(ms));
	l23_apply_bands(&ms, 0x1b);
	assert(enabled(975) && enabled(1) && enabled(512) && enabled(1024) && enabled(1322) && !enabled(128));
	return 0;
}
