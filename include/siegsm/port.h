/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>

enum siegsm_pin_result {
	SIEGSM_PIN_OK,
	SIEGSM_PIN_WRONG,
	SIEGSM_PIN_BLOCKED,
};

/* Implemented by the application. Called from the layer 1 worker. */
void siegsm_port_radio(bool on);
void siegsm_port_pin_result(enum siegsm_pin_result result, uint8_t tries);
