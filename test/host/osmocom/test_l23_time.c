/* SPDX-License-Identifier: MIT */
/* The network's time out of MM and GMM INFORMATION (TS 24.008 10.5.3.8, 10.5.3.9, 10.5.3.12). */
#undef NDEBUG
#include <assert.h>
#include <string.h>

#include <siegsm/l23/osmo_l23_time.h>
#include <siegsm/port/os.h>

#include "events.h"
#include "l23_names.h"

static unsigned named;

void l23_names_received(const uint8_t *ies, size_t len) {
	(void)ies;
	named += len != 0;
}

static unsigned events;
static struct siegsm_network_time told;

uint64_t siegsm_time_us(void) {
	return 123456789;
}

void siegsm_event_network_time(const struct siegsm_network_time *t) {
	events++;
	told = *t;
}

static struct siegsm_network_time t;

static bool time_tz(uint8_t year, uint8_t mon, uint8_t day, uint8_t hour, uint8_t min, uint8_t sec,
                    uint8_t zone) {
	const uint8_t ie[] = {0x47, year, mon, day, hour, min, sec, zone};

	return osmo_l23_time_decode(ie, sizeof(ie), &t);
}

int main(void) {
	/* 2026-12-24 18:05:09 UTC, zone +1:00. */
	assert(time_tz(0x62, 0x21, 0x42, 0x81, 0x50, 0x90, 0x40));
	assert(t.has_utc && t.utc == 1798135509 && t.has_zone && t.zone_min == 60 && !t.has_dst);
	/* Both ends of the century, and a leap day. */
	assert(time_tz(0x00, 0x10, 0x10, 0, 0, 0, 0) && t.utc == 946684800 && t.zone_min == 0);
	assert(time_tz(0x99, 0x21, 0x13, 0x32, 0x95, 0x95, 0) && t.utc == 4102444799);
	assert(time_tz(0x82, 0x20, 0x92, 0, 0, 0, 0) && t.utc == 1835395200);
	assert(time_tz(0x82, 0x30, 0x10, 0, 0, 0, 0) && t.utc == 1835481600);
	/* Zones: -3:30, -11:00, +5:45, +14:00. */
	assert(time_tz(0x62, 0x21, 0x42, 0, 0, 0, 0x49) && t.zone_min == -210);
	assert(time_tz(0x62, 0x21, 0x42, 0, 0, 0, 0x4c) && t.zone_min == -660);
	assert(time_tz(0x62, 0x21, 0x42, 0, 0, 0, 0x32) && t.zone_min == 345);
	assert(time_tz(0x62, 0x21, 0x42, 0, 0, 0, 0x65) && t.zone_min == 840);
	/* An impossible zone leaves the time, an impossible time the zone. */
	assert(time_tz(0x62, 0x21, 0x42, 0, 0, 0, 0x75) && t.has_utc && !t.has_zone);
	assert(time_tz(0x62, 0x21, 0x42, 0, 0, 0, 0xff) && t.has_utc && !t.has_zone);
	static const uint8_t bad[][6] = {
	        {0x6a, 0x21, 0x42, 0, 0, 0}, {0xa6, 0x21, 0x42, 0, 0, 0}, {0x62, 0x00, 0x42, 0, 0, 0},
	        {0x62, 0x31, 0x42, 0, 0, 0}, {0x62, 0x21, 0x00, 0, 0, 0}, {0x62, 0x21, 0x23, 0, 0, 0},
	        {0x62, 0x20, 0x92, 0, 0, 0}, {0x62, 0x21, 0x42, 0x42, 0, 0},
	        {0x62, 0x21, 0x42, 0, 0x06, 0}, {0x62, 0x21, 0x42, 0, 0, 0x06}};
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		const uint8_t *b = bad[i];

		assert(time_tz(b[0], b[1], b[2], b[3], b[4], b[5], 0x40));
		assert(!t.has_utc && !t.utc && t.has_zone && t.zone_min == 60);
		assert(!time_tz(b[0], b[1], b[2], b[3], b[4], b[5], 0xff));
	}

	/* The zone's own element, alone and beside a time whose zone is invalid. */
	assert(osmo_l23_time_decode((const uint8_t[]){0x46, 0x0a}, 2, &t));
	assert(!t.has_utc && t.has_zone && t.zone_min == -300);
	assert(!osmo_l23_time_decode((const uint8_t[]){0x46, 0xaa}, 2, &t));

	/* What osmo-msc sends: names, zone and time, daylight saving. */
	const uint8_t info[] = {0x43, 3, 0x81, 0x41, 0x01, 0x45, 2, 0x80, 0x41, 0x47, 0x62, 0x70,
	                        0x10, 0x21, 0, 0, 0x80, 0x49, 1, 1};
	assert(osmo_l23_time_decode(info, sizeof(info), &t));
	assert(t.utc == 1782907200 && t.zone_min == 120 && t.has_dst && t.dst_hours == 1);
	assert(osmo_l23_time_decode((const uint8_t[]){0x46, 0x40, 0x49, 1, 3}, 5, &t) && !t.has_dst);
	/* Nothing of the time, and every cut of the message: no read past the end. */
	assert(!osmo_l23_time_decode(info, 9, &t));
	assert(!osmo_l23_time_decode(info, 0, &t));
	for (size_t n = 10; n < 17; n++)
		assert(!osmo_l23_time_decode(info, n, &t));

	osmo_l23_time_rx(info, 9);
	assert(!events);
	osmo_l23_time_rx(info, sizeof(info));
	assert(events == 1 && told.received_us == 123456789 && told.utc == 1782907200 && named == 2);
	return 0;
}
