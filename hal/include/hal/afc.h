/* SPDX-License-Identifier: MIT */
/*
 * The AFC output (doc/hw/gsm-l1-rf.md fact 4): a 15-bit pulse-number-modulation value that pulls
 * the 26 MHz reference, with an output enable. One user: platform/gsm-l1 (and the HAL tests).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* The stock's value before its AFC loop runs (gsm-l1-dsp.md fact 18). */
#define HAL_AFC_START 0x4800u

/* Module clock on. */
void hal_afc_init(void);
/* value is 0..0x7FFF; the output is driven while enable is set. */
void hal_afc_set(uint16_t value, bool enable);
