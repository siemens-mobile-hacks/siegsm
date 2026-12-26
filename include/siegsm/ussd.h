/* SPDX-License-Identifier: MIT */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* TS 24.090 USSD-String is at most 160 octets, or 182 GSM septets. */
#define SIEGSM_USSD_TEXT 549
#define SIEGSM_USSD_OCTETS 160
#define SIEGSM_USSD_SEPTETS 182
/* The default alphabet, DCS 0F. -EILSEQ for a character outside it, -E2BIG, or -EINVAL for "". */
int siegsm_ussd_encode(const char *text, uint8_t data[SIEGSM_USSD_OCTETS], size_t *bytes);
int siegsm_ussd_decode(uint8_t dcs, const uint8_t *data, size_t bytes,
        char text[SIEGSM_USSD_TEXT]);
