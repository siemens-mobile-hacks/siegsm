/* SPDX-License-Identifier: MIT */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* TS 24.090 USSD-String is at most 160 octets, or 182 GSM septets. */
#define SIEGSM_USSD_TEXT 549
int siegsm_ussd_decode(uint8_t dcs, const uint8_t *data, size_t bytes,
        char text[SIEGSM_USSD_TEXT]);
