/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <siegsm/sms.h>

#define SIEGSM_CBCH_FILTERS 8
#define SIEGSM_CBCH_ALL_LANGUAGES (1u << 15)

struct siegsm_cbch_filter {
	uint16_t first, last;
	uint32_t languages;
	bool invert;
};

struct siegsm_cbch_page {
	uint16_t id, serial;
	uint8_t dcs, page, pages;
	char text[SIEGSM_SMS_TEXT];
};

/* Replace all subscriptions. A count of zero disables reception. */
int siegsm_cbch_subscribe(const struct siegsm_cbch_filter *filters, unsigned count);
/* Copy the current list. Return its length or -ENOSPC. */
int siegsm_cbch_filters(struct siegsm_cbch_filter *filters, unsigned capacity);
/* Read one page (one-based) of the latest complete message. */
int siegsm_cbch_read(unsigned page, struct siegsm_cbch_page *out);
