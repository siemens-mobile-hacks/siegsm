/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include "l23_bands.h"
#include <osmocom/bb/common/l23_app.h>

const struct l23_app_info l23_app_info = {0};

static struct osmocom_ms ms;

static int enabled(unsigned int index) {
	return !!(ms.settings.freq_map[index >> 3] & (1u << (index & 7)));
}

int main(void) {
	for (unsigned int mask = 0; mask < 64; mask++) {
		ms.support.p_gsm = ms.support.e_gsm = ms.support.gsm_850 = 1;
		ms.support.dcs = ms.support.pcs = 1;
		ms.settings.p_gsm = ms.settings.e_gsm = ms.settings.gsm_850 = 1;
		ms.settings.dcs = ms.settings.pcs = 1;
		l23_apply_bands(&ms, mask);
		assert(enabled(1) == !!(mask & 1) && enabled(124) == enabled(1));
		assert(enabled(0) == !!(mask & 2) && enabled(975) == enabled(0));
		assert(enabled(512) == !!(mask & 8) && enabled(885) == enabled(512));
		assert(enabled(1024) == !!(mask & 16) && enabled(1322) == enabled(1024));
		assert(enabled(128) == !!(mask & 32) && enabled(251) == enabled(128));
	}
	ms.settings.dcs = 0;
	l23_apply_bands(&ms, 0x3b);
	assert(!enabled(512) && ms.support.dcs);
	return 0;
}
