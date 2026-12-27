/* SPDX-License-Identifier: MIT */
/*
 * The SIM's PIN and PUK, as the user typed them (l23_sim.c): osmo_l23_sim_pin() and
 * osmo_l23_sim_unblock() hand them to layer23's select loop, which does what the mobile app's VTY
 * commands "sim pin" and "sim unblock-pin" do; the card's answer comes back through layer 1, where
 * the status word of VERIFY or UNBLOCK CHV tells the application.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* osmo_l23_sim_init() runs in layer23's thread, from the L1CTL transport's layer2_open(). */
void osmo_l23_sim_init(void);

/* 0: queued; -ENOTCONN: no app running; -EINVAL: not 4 to 8 digits. */
int osmo_l23_sim_pin(const char *pin);

/* Unblock a PIN blocked by wrong entries: the PUK and the PIN that takes the old one's place.
 * Every wrong PUK costs one of the card's (usually ten) tries, and after the last the SIM is
 * unusable for good: call it once for what the user typed. The answer is the puk_result
 * callback. 0: queued; -ENOTCONN: no app running; -EINVAL: the PUK is not 8 digits or the PIN
 * not 4 to 8; -EBUSY: a PIN or PUK still waits. */
int osmo_l23_sim_unblock(const char *puk, const char *new_pin);

/* The other uses of the SIM's codes, on a card that is read and asks for nothing. */
enum l23_sim_code {
	L23_SIM_CHANGE_PIN,   /* the PIN, the new one; only while the PIN is asked for at the start */
	L23_SIM_CHANGE_PIN2,  /* PIN2, the new one */
	L23_SIM_UNBLOCK_PIN2, /* PUK2, the new PIN2 */
	L23_SIM_PIN_ON,       /* ask for the PIN at the card's start: the PIN */
	L23_SIM_PIN_OFF,      /* the PIN */
	/* Only in code_result: what osmo_l23_fdn_switch() and osmo_l23_fdn_write() did. */
	L23_SIM_FDN_ON,
	L23_SIM_FDN_OFF,
	L23_SIM_FDN_WRITE,
};

/* Gives the card what the user typed, once: it is never sent again by itself, except for a PIN that
 * the card accepted, after a reset of the same card with all three tries left (siegsm/sim.h). Lengths and digits are
 * checked here (a PIN 4 to 8, a PUK 8; new_code NULL for PIN_ON and PIN_OFF). The answer is the
 * code_result callback, also when the card has gone meanwhile (SIEGSM_PIN_ERROR). 0: queued;
 * -ENOTCONN: no app running; -EINVAL; -EBUSY: another code still waits. */
int osmo_l23_sim_code(enum l23_sim_code code, const char *now, const char *new_code);

/* The card answers again (services/telephony's retry): layer23 takes it as the VTY command
 * "sim reader" would, unless it already has one. 0: queued; -ENOTCONN: no app running. */
int osmo_l23_sim_insert(void);

/* The card says that its files changed (SIM Toolkit's REFRESH): once it is read and no call is on, the
 * phone leaves the network, reads the whole card again and registers. The card isn't reset, so no
 * PIN is needed. 0: queued; -EBUSY: during a call; -ENOTCONN: no app running. Any thread. */
int osmo_l23_sim_refresh(void);

/* Reads the card's files for siegsm/sim_info.h, all of them again or only those that nobody has read
 * yet: its data, the network lists, and every record of the messages, the contacts and the other
 * number lists, to count them. File after
 * file in the queue of all SIM jobs, between a registration's and never during a call, which ends it.
 * Files that need the PIN are left out until it was given. 0: queued, or going on already; -EBUSY:
 * during a call; -ENOTCONN: no app running. Any thread, as the question whether it goes on. */
int osmo_l23_sim_look(bool all);
bool osmo_l23_sim_looking(void);

/* The card was reset and has no accepted PIN any more (sim_take_pin_lost()): a card that was read
 * asks for its PIN again. Any thread. */
void osmo_l23_sim_pin_lost(void);
/* For layer23's patched sim.c: the answer to a job's command, and what SELECT told of its file (GSM
 * 11.11 9.2.1: the file status, the size, and a record's length or 0). */
void osmo_l23_sim_answered(unsigned handle, uint8_t sw1);
void osmo_l23_sim_selected(unsigned handle, uint8_t status, unsigned bytes, unsigned record);

struct osmocom_ms;
void osmo_l23_subscr_pin_lost(struct osmocom_ms *ms); /* layer23's thread, common/subscriber.c */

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
