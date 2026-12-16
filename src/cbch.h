/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>

void cbch_reset(void);
bool cbch_si4(const uint8_t block[23], uint16_t arfcn, uint8_t *tsc);
/* True if more blocks are needed for the current page. */
bool cbch_block(uint32_t fn, bool good, const uint8_t block[23]);
