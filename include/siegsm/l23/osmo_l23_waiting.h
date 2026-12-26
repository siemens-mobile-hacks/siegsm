/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

/* What waits for the user in the network's mailboxes, as the SIM keeps it (EF-MWIS, CPHS). */
enum l23_waiting_kind {
	L23_WAITING_VOICE,
	L23_WAITING_FAX,
	L23_WAITING_EMAIL,
	L23_WAITING_OTHER,
	L23_WAITING_KINDS,
};
#define L23_WAITING_SOME 0xff /* how many is not known */

/* The SIM's state, once it is read and only when it keeps one; on layer23's thread. */
typedef void (*l23_waiting_fn)(const uint8_t count[L23_WAITING_KINDS]);
void osmo_l23_waiting_callback(l23_waiting_fn fn);
/* Keeps a new state on the SIM, if it has a file for it. On layer23's thread: from the SMS receive
 * callback. */
void osmo_l23_waiting_keep(const uint8_t count[L23_WAITING_KINDS]);
