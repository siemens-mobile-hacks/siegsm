/* SPDX-License-Identifier: MIT */
/* No search for neighbours in a channel's idle frames, in place of l1_neighbour.c. */
#include "l1_internal.h"

void l1_neighbour_reset(void) {}
void l1_neighbour_stop(void) {}
void l1_neighbour_level(unsigned int i, uint8_t rxlev) { (void)i; (void)rxlev; }
void l1_neighbour_frame(void) {}
bool l1_neighbour_waits(void) { return false; }
bool l1_neighbour_quiet(uint32_t next) { (void)next; return false; }
bool l1_neighbour_window(unsigned int bank) { (void)bank; return false; }
bool l1_neighbour_idle(void) { return false; }
