/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>

void cbch_reset(void);
void cbch_resync(void);
void cbch_si3(const uint8_t block[23]);
bool cbch_si4(const uint8_t block[23], uint16_t arfcn, uint8_t *tsc);
/* Continue this page or skip its tail and the returned number of later pages. */
#define CBCH_MORE (-1)
int cbch_block(uint32_t fn, bool good, const uint8_t block[23]);
