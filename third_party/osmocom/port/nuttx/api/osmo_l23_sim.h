/* SPDX-License-Identifier: MIT */
/*
 * The SIM's PIN, as the user typed it (l23_sim.c): osmo_l23_sim_pin() hands it to layer23's
 * select loop, which does what the mobile app's VTY command "sim-pin" does; the card's answer
 * comes back through layer 1, where the VERIFY CHV status word tells the telephony service.
 */
#pragma once

/* osmo_l23_sim_init() runs in layer23's thread, from the L1CTL transport's layer2_open(). */
void osmo_l23_sim_init(void);

/* 0: queued; -ENOTCONN: no app running; -EINVAL: not 4 to 8 digits. */
int osmo_l23_sim_pin(const char *pin);

/* The card answers again (services/telephony's retry): layer23 takes it as the VTY command
 * "sim reader" would, unless it already has one. 0: queued; -ENOTCONN: no app running. */
int osmo_l23_sim_insert(void);
