/* SPDX-License-Identifier: MIT */
#pragma once

/* Fixed dialling: the SIM lets the phone reach only the numbers of its own list. The card decides
 * (EF-ADN invalidated); there is nothing to switch here. Any thread. */

/* Whether number may be called, written to, or (a code such as "*100#") sent as USSD: 0, -EACCES
 * when it doesn't begin with an entry of the list, or -EAGAIN while the card's files are read (a card
 * whose files say nothing about fixed dialling counts as one with it off). Not
 * for emergency numbers, which are always allowed. osmo_l23_call_dial(), osmo_l23_sms_send() and
 * osmo_l23_ussd_send() ask by themselves. */
int osmo_l23_fdn_check(const char *number);
/* 1: on, 0: off, -1: not known yet. */
int osmo_l23_fdn_state(void);
