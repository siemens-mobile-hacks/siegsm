/* SPDX-License-Identifier: MIT */
/*
 * The network's time (l23_time.c): the time, zone and daylight saving elements of MM INFORMATION
 * and GMM INFORMATION (TS 24.008 9.2.15a, 9.4.19), given to the application's network_time
 * callback (siegsm/siegsm.h).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct siegsm_network_time {
	uint64_t received_us; /* siegsm_time_us() when the message was handled */
	int64_t utc;          /* seconds since 1970 */
	int16_t zone_min;     /* local time less UTC, daylight saving included */
	uint8_t dst_hours;    /* how much of zone_min is daylight saving, 0 to 2 */
	bool has_utc, has_zone, has_dst;
};

/* The elements after the message's header. false: neither a valid time nor a valid zone. An
 * element with impossible contents counts as absent. received_us is left alone. */
bool osmo_l23_time_decode(const uint8_t *ies, size_t len, struct siegsm_network_time *out);

/* Layer23's thread, for every INFORMATION message. Its names go to l23_names.c. */
void osmo_l23_time_rx(const uint8_t *ies, size_t len);
