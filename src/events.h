/* SPDX-License-Identifier: MIT */
/* The application's callbacks of siegsm_init(), for SieGSM's own sources. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <siegsm/siegsm.h>

void siegsm_event_radio(bool on);
void siegsm_event_pin_result(enum siegsm_pin_result result, uint8_t tries);
void siegsm_event_puk_result(enum siegsm_pin_result result, uint8_t tries);
void siegsm_event_code_result(enum l23_sim_code code, enum siegsm_pin_result result, uint8_t tries);
void siegsm_event_network_time(const struct siegsm_network_time *t);
bool siegsm_event_toolkit(void); /* false: the application has none */
