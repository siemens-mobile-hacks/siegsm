/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <stddef.h>

#include <siegsm/siegsm.h>

#include "events.h"

static struct siegsm_config config;

uint32_t siegsm_version(void) {
	return SIEGSM_API_VERSION;
}

int siegsm_init(const struct siegsm_config *cfg) {
	if (!cfg || (cfg->api_version >> 16) != SIEGSM_API_VERSION_MAJOR)
		return -EINVAL;
	config = *cfg;
	return 0;
}

void siegsm_event_radio(bool on) {
	if (config.radio)
		config.radio(config.ctx, on);
}

void siegsm_event_pin_result(enum siegsm_pin_result result, uint8_t tries) {
	if (config.pin_result)
		config.pin_result(config.ctx, result, tries);
}

void siegsm_event_puk_result(enum siegsm_pin_result result, uint8_t tries) {
	if (config.puk_result)
		config.puk_result(config.ctx, result, tries);
}

void siegsm_event_code_result(enum l23_sim_code code, enum siegsm_pin_result result, uint8_t tries) {
	if (config.code_result)
		config.code_result(config.ctx, code, result, tries);
}

void siegsm_event_network_time(const struct siegsm_network_time *t) {
	if (config.network_time)
		config.network_time(config.ctx, t);
}

bool siegsm_event_toolkit(void) {
	if (config.toolkit)
		config.toolkit(config.ctx);
	return config.toolkit;
}
