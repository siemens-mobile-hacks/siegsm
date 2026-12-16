/* SPDX-License-Identifier: MIT */
/*
 * The SIM's PIN, as the user typed it (l23_sim.c): osmo_l23_sim_pin() hands it to layer23's
 * select loop, which does what the mobile app's VTY command "sim-pin" does; the card's answer
 * comes back through layer 1, where the VERIFY CHV status word tells the telephony service.
 */
#pragma once

#include <stdint.h>

/* osmo_l23_sim_init() runs in layer23's thread, from the L1CTL transport's layer2_open(). */
void osmo_l23_sim_init(void);

/* 0: queued; -ENOTCONN: no app running; -EINVAL: not 4 to 8 digits. */
int osmo_l23_sim_pin(const char *pin);

/* The card answers again (services/telephony's retry): layer23 takes it as the VTY command
 * "sim reader" would, unless it already has one. 0: queued; -ENOTCONN: no app running. */
int osmo_l23_sim_insert(void);

/* Ask the mobile and packet stacks to detach on their own thread.
 * The L1 worker continues serving the link until completion or its deadline. */
void osmo_l23_sim_suspend(void);
int osmo_l23_sim_detaching(void);
void osmo_l23_sim_resume(void);

/* The MM detach end handler has invalidated the subscriber. */
void osmo_l23_sim_detached(void);

#define L23_SIM_SMS_SIZE 176
/* Absolute EF-SMS records 1..254. A new read supersedes an uncollected
 * result. Poll with the returned ticket until the result differs from
 * -EAGAIN. Tickets expire after five seconds. No caller buffer is retained. */
int osmo_l23_sim_sms_start(unsigned record, uint32_t *ticket);
int osmo_l23_sim_sms_poll(uint32_t ticket, uint8_t record[L23_SIM_SMS_SIZE], unsigned *count);
/* SELECT response on the Layer 23 thread. */
void osmo_l23_sim_sms_size(uint32_t handle, unsigned bytes, unsigned stride);

/* On success the job owns the malloc'd array of count consecutive EF-SMS
 * records. Poll returns the first one-based slot after all readbacks match.
 * On failure some records may have been written. Never retry automatically. */
int osmo_l23_sim_sms_append(uint8_t *data, unsigned count, uint32_t *ticket);
int osmo_l23_sim_sms_result(uint32_t ticket);
int osmo_l23_sim_sms_updating(uint32_t handle, unsigned record);
