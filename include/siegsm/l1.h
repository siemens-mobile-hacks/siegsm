/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Starts layer 1 and its worker thread, and waits for the layer's answer: 0, or -errno when
 * it refused; -EBUSY while it runs. After l1_stop() or a failed start it can be called again: it
 * waits for the old worker to end and starts from a clean state. Not from an event callback. */
int l1_start(void);
/* The layer back to idle: the worker stops at its next turn, and no transmitter stays on. */
void l1_stop(void);
/* Radio off|on (a console command or the user's GSM switch): layer 1 stopped (no receive, no transmit) or started again under the
 * running stack, within about a second. 0, -ENOTCONN when the layer never started, -EIO when it
 * did not switch (on: the layer refused to start again; the radio stays off). */
int l1_radio(bool on);
/* Off with at most detach_ms (up to 5 s, l1_radio()'s) for the network's answer to the detach: for a
 * battery that can't carry the transmitter much longer. Returns within detach_ms + 2 s whatever the
 * layer does. */
int l1_radio_off(uint32_t detach_ms);
/* The same without waiting for the switch: 0 once the worker is told, or as l1_radio(). */
int l1_radio_set(bool on);
/* Before l1_start(): off keeps layer 1 down from the start (GSM off, the user's setting). */
void l1_radio_initial(bool on);
bool l1_radio_on(void);
/* On, or on its way there. */
bool l1_radio_wanted(void);
/* PIN attempts left as the card last said (0 blocked), -1 when it has not. Any thread. */
int l1_pin_tries(void);
/* The same for the PUK; 0: the SIM is unusable for good. */
int l1_puk_tries(void);
/* The same for PIN2 and PUK2. */
int l1_pin2_tries(void);
int l1_puk2_tries(void);
/* Whether the card asks for the PIN at its start: 0, 1, or -1 when it has not told. */
int l1_pin_on(void);
/* Requests layer23 sent that the layer's queue had no room for. */
uint32_t l1_dropped(void);
/* Prints the traffic with layer23 by message: "telephony: l1 requests ... | indications ...". */
void l1_report(void);
void l1_report_timing(void);
/* The counters that tell a search from a camped stack, in one piece of a line:
 * "pm=<n> fbsb=<n> ccch_mode=<n> dm_est=<n> data_ind=<n>". */
void l1_brief(char *buf, size_t size);
