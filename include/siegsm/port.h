/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Implemented by the application. Called from the layer 1 worker. */
void siegsm_port_radio(bool on);
void siegsm_port_pin_result(uint8_t result, uint8_t tries);
