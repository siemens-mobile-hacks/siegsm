/* SPDX-License-Identifier: MIT */
/* The application's callbacks of siegsm_init(), for SieGSM's own sources. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <siegsm/siegsm.h>

void siegsm_event_radio(bool on);
void siegsm_event_pin_result(enum siegsm_pin_result result, uint8_t tries);
