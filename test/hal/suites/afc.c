/* SPDX-License-Identifier: MIT */
/* hal/afc: CLC and AFCVAL as the stock writes them (doc/hw/gsm-l1-rf.md fact 4). */
#include <pmb887x.h>

#include <hal/afc.h>

#include "../tap.h"

HALTEST_SUITE(afc) {
	hal_afc_init();
	tap_eq_u32("AFC clock on (CLC = 0x100)", 0x100, AFC_CLC);
	tap_eq_u32("AFCVAL at the stock's start-up value, output off", 0x4800, AFC_AFCVAL);
	hal_afc_set(0x1234, true);
	tap_eq_u32("AFCVAL value with the output on", 0x8000 | 0x1234, AFC_AFCVAL);
	hal_afc_set(0xFFFF, false);
	tap_eq_u32("AFCVAL keeps 15 bits", 0x7FFF, AFC_AFCVAL);
	hal_afc_set(HAL_AFC_START, false);
}
