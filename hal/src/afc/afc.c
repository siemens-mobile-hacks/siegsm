/* SPDX-License-Identifier: MIT */
/* The AFC registers (doc/hw/gsm-l1-rf.md fact 4): CLC = 0x100 and AFCVAL as the stock writes them. */
#include <stdbool.h>
#include <stdint.h>

#include <hal/afc.h>
#include <pmb887x.h>

void hal_afc_init(void) {
	AFC_CLC = 0x100;
	AFC_AFCVAL = HAL_AFC_START;
}

void hal_afc_set(uint16_t value, bool enable) {
	AFC_AFCVAL = (value & 0x7FFFu) | (enable ? AFC_AFCVAL_ENAFC : 0);
}
