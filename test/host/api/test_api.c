/* SPDX-License-Identifier: MIT */
/* Every public and port header on its own include path, and siegsm_init()'s version check. */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stddef.h>

#include <siegsm/siegsm.h>
#include <siegsm/port/l1hw.h>
#include <siegsm/port/log.h>
#include <siegsm/port/net.h>
#include <siegsm/port/os.h>
#include <siegsm/port/simhw.h>

#include "events.h"

static int radio_calls, pin_calls;
static bool radio_on;
static enum siegsm_pin_result pin;
static uint8_t pin_tries;

static void on_radio(void *ctx, bool on) {
	assert(ctx == &radio_calls);
	radio_calls++;
	radio_on = on;
}

static void on_pin(void *ctx, enum siegsm_pin_result result, uint8_t tries) {
	assert(ctx == &radio_calls);
	pin_calls++;
	pin = result;
	pin_tries = tries;
}

static int puk_calls, time_calls;

static void on_puk(void *ctx, enum siegsm_pin_result result, uint8_t tries) {
	assert(ctx == &radio_calls && result == SIEGSM_PIN_BLOCKED && !tries);
	puk_calls++;
}

static void on_time(void *ctx, const struct siegsm_network_time *t) {
	assert(ctx == &radio_calls && t->has_zone && t->zone_min == -210);
	time_calls++;
}

static int code_calls;

static void on_code(void *ctx, enum l23_sim_code code, enum siegsm_pin_result result, uint8_t tries) {
	assert(ctx == &radio_calls && code == L23_SIM_CHANGE_PIN2 && result == SIEGSM_PIN_WRONG);
	assert(tries == 1);
	code_calls++;
}

static int toolkit_calls;

static void on_toolkit(void *ctx) {
	assert(ctx);
	toolkit_calls++;
}

int main(void) {
	assert(siegsm_version() == SIEGSM_API_VERSION);
	assert(SIEGSM_API_VERSION == SIEGSM_API_VERSION_OF(SIEGSM_API_VERSION_MAJOR,
	                                                   SIEGSM_API_VERSION_MINOR,
	                                                   SIEGSM_API_VERSION_PATCH));
	/* No callbacks yet: the events go nowhere. */
	siegsm_event_radio(true);
	assert(siegsm_init(NULL) == -EINVAL);
	struct siegsm_config cfg = {
		.api_version = SIEGSM_API_VERSION_OF(SIEGSM_API_VERSION_MAJOR + 1, 0, 0),
		.ctx = &radio_calls, .radio = on_radio, .pin_result = on_pin,
	};
	assert(siegsm_init(&cfg) == -EINVAL);
	cfg.api_version = SIEGSM_API_VERSION_OF(SIEGSM_API_VERSION_MAJOR, 99, 0);
	assert(siegsm_init(&cfg) == 0);
	cfg.radio = NULL; /* copied: a later change of the caller's struct has no effect */
	siegsm_event_radio(true);
	siegsm_event_pin_result(SIEGSM_PIN_WRONG, 2);
	assert(radio_calls == 1 && radio_on);
	assert(pin_calls == 1 && pin == SIEGSM_PIN_WRONG && pin_tries == 2);
	siegsm_event_puk_result(SIEGSM_PIN_BLOCKED, 0);
	siegsm_event_network_time(&(struct siegsm_network_time){.has_zone = true, .zone_min = -210});
	siegsm_event_code_result(L23_SIM_CHANGE_PIN2, SIEGSM_PIN_WRONG, 1);
	assert(!siegsm_event_toolkit());
	cfg.code_result = on_code;
	cfg.toolkit = on_toolkit;
	cfg.puk_result = on_puk;
	cfg.network_time = on_time;
	assert(siegsm_init(&cfg) == 0);
	siegsm_event_puk_result(SIEGSM_PIN_BLOCKED, 0);
	siegsm_event_network_time(&(struct siegsm_network_time){.has_zone = true, .zone_min = -210});
	siegsm_event_code_result(L23_SIM_CHANGE_PIN2, SIEGSM_PIN_WRONG, 1);
	assert(siegsm_event_toolkit());
	assert(puk_calls == 1 && time_calls == 1 && code_calls == 1 && toolkit_calls == 1);
	assert(sizeof(siegsm_sem_t) == SIEGSM_OS_OPAQUE_SIZE);
	assert(L1HW_TPU_FRAME_TICKS == 10000u && L1HW_RF_CHANNELS == 971u);
	return 0;
}
