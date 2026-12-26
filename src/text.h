/* SPDX-License-Identifier: MIT */
/* The texts of SIM files and Toolkit commands (sms.c). -E2BIG: no space. */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* coding: 0 GSM characters packed, 4 one per octet, 8 UCS-2. */
int stk_string(unsigned coding, const uint8_t *data, size_t n, char *text, size_t space);
/* An alpha identifier, TS 11.11 annex B. */
int stk_alpha(const uint8_t *data, size_t n, char *text, size_t space);
/* The other way, the shortest coding that has every character: the octets used, -EILSEQ (no UTF-8, or
 * beyond 16 bits) or -E2BIG. The rest of data is the caller's to fill. */
int stk_alpha_encode(const char *text, uint8_t *data, size_t space);
