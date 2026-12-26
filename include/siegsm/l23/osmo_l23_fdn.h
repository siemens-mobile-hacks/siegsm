/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>

/* Fixed dialling: the SIM lets the phone reach only the numbers of its own list. The card decides
 * (EF-ADN invalidated). Any thread. */

/* Whether number may be called, written to, or (a code such as "*100#") sent as USSD: 0, -EACCES
 * when it doesn't begin with an entry of the list, or -EAGAIN while the card's files are read (a card
 * whose files say nothing about fixed dialling counts as one with it off). Not
 * for emergency numbers, which are always allowed. osmo_l23_call_dial(), osmo_l23_sms_send() and
 * osmo_l23_ussd_send() ask by themselves. */
int osmo_l23_fdn_check(const char *number);
/* 1: on, 0: off, -1: not known yet. */
int osmo_l23_fdn_state(void);

#define L23_FDN_NAME   64 /* UTF-8; a longer one is shown cut */
#define L23_FDN_NUMBER 42

struct l23_fdn_entry {
	char name[L23_FDN_NAME];
	char number[L23_FDN_NUMBER]; /* "+" and digits, * and #, ? for any digit; "": the place is free */
	bool cut; /* the number's end couldn't be read: the entry allows nothing */
};

/* The places of the SIM's list, also with fixed dialling off: -EAGAIN while it is read, -ENOTSUP
 * when the card has no fixed dialling. */
int osmo_l23_fdn_count(void);
/* Place 1 and up. -EINVAL: there is no such place; -EIO: it couldn't be read; or count's error. */
int osmo_l23_fdn_get(unsigned record, struct l23_fdn_entry *out);

/* Both need PIN2, 4 to 8 digits, given to the card once as the user typed it: a wrong one costs one of
 * its tries. NULL when the card accepted it since it was inserted. After 0 one code_result
 * follows (L23_SIM_FDN_ON, _OFF or _WRITE), also when the card has gone meanwhile:
 * SIEGSM_PIN_WRONG and _BLOCKED are PIN2's, and with NULL mean that the card asks for it (no try was
 * spent); SIEGSM_PIN_ERROR, the card refused the change or didn't answer, and its files are read again.
 * -ENOTCONN: no app running; -EBUSY: another code or change is on its way; -EINVAL: PIN2. */

/* -EPERM: it is so already; -EAGAIN: not known yet; -ENOTSUP. */
int osmo_l23_fdn_switch(bool on, const char *pin2);
/* An empty number frees the place. A number has 20 digits at most here (-E2BIG); -ENAMETOOLONG: the
 * card has no room for the name; -EILSEQ: the name is no UTF-8; or osmo_l23_fdn_get()'s errors. */
int osmo_l23_fdn_write(unsigned record, const char *name, const char *number, const char *pin2);
