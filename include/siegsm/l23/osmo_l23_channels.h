/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The channels of the networks used last (gsm322.c's BA lists), so that the next start looks there
 * before it searches all bands. The stack reads them at its start from "<name>.ba" beside its
 * configuration ("1.ba") and never writes the file while it runs: that is the application's, best
 * when the radio is off, since the list changes with almost every cell.
 */
#define L23_CHANNELS_NETWORKS 4
#define L23_CHANNELS_MAX      (14 + L23_CHANNELS_NETWORKS * 170)

/* The file's contents, or 0: nothing has changed since the start. Any thread. */
size_t osmo_l23_channels(uint8_t *out, size_t size);
bool osmo_l23_channels_valid(const uint8_t *file, size_t bytes);

/* gsm322.c, at each change. */
void l23_channels_set(const uint8_t *file, size_t bytes);
