/* SPDX-License-Identifier: MIT */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define STK_ITEMS 32
#define STK_TEXT 768

struct siegsm_menu {
	uint8_t count, ids[STK_ITEMS];
	uint16_t labels[STK_ITEMS];
	char strings[STK_TEXT]; /* title, then NUL-terminated UTF-8 labels */
};

typedef int (*siegsm_apdu_fn)(const uint8_t *, size_t, uint8_t *, size_t);
int siegsm_menu_load(siegsm_apdu_fn send, struct siegsm_menu *menu);
int siegsm_menu_select(siegsm_apdu_fn send, uint8_t item, char text[STK_TEXT], uint8_t details[3]);
int siegsm_menu_done(siegsm_apdu_fn send, const uint8_t details[3]);
