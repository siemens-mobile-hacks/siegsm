/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <osmocom/gsm/gsm23003.h>

/* A two-digit MNC matches the first two digits, except that in MCC
 * 310-316 its implied third digit is zero (EL71 PLMN_Compare). */
static inline bool siegsm_plmn_match(const struct osmo_plmn_id *a, const struct osmo_plmn_id *b)
{
	if (a->mcc != b->mcc)
		return false;
	if (a->mnc_3_digits == b->mnc_3_digits)
		return a->mnc == b->mnc;
	unsigned int two = a->mnc_3_digits ? b->mnc : a->mnc;
	unsigned int three = a->mnc_3_digits ? a->mnc : b->mnc;
	if (a->mcc >= 310 && a->mcc <= 316)
		return two * 10 == three;
	return two == three / 10;
}

struct osmocom_ms;

/* The networks that the registered one calls equivalent: 3 octets each; none forgets them. */
void siegsm_set_equivalents(struct osmocom_ms *ms, const struct osmo_plmn_id *registered,
	const uint8_t *list, unsigned len);
/* The SIM's access classes that count in a network. */
struct gsm_subscriber;
uint16_t siegsm_access_classes(struct gsm_subscriber *subscr, const struct osmo_plmn_id *network);
bool siegsm_same_network(const struct osmo_plmn_id *a, const struct osmo_plmn_id *b);
