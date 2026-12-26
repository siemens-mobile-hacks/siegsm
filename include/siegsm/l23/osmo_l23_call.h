/* SPDX-License-Identifier: MIT */
/*
 * Calls through the mobile app's built-in MNCC handler (l23_call.c): services/telephony polls
 * osmo_l23_call_status() and sends its requests with osmo_l23_call_*(). Plain data, so that
 * service needs no Osmocom header.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* Layer23 replaces these optional records on every card change. NULL clears them. */
void osmo_l23_call_set_sim_ecc(const uint8_t *records, size_t bytes);
/* Optional read-only device defaults, independent of the current SIM. */
void osmo_l23_call_set_device_ecc(const uint8_t records[4]);
bool osmo_l23_call_emergency(const char *number);

#define L23_NUMBER_MAX 32

/* The same values as the telephony service's enum telephony_call_state. */
enum l23_call_state {
	L23_CALL_NONE = 0,   /* no call, and none just ended */
	L23_CALL_DIALING,    /* outgoing: the number is being called (SETUP sent, CALL PROCEEDING) */
	L23_CALL_ALERTING,   /* outgoing: the other phone rings (ALERTING) */
	L23_CALL_INCOMING,   /* incoming: the network offers a call */
	L23_CALL_ACTIVE,     /* connected; with a cause: the network ended the call and plays its
	                      * announcement until osmo_l23_call_hangup() or its RELEASE */
	L23_CALL_HELD,       /* connected, on hold; with a cause: why the second number dialled
	                      * meanwhile wasn't reached, until the call goes on */
	L23_CALL_ENDED,      /* the call is over; cause says why (0: it ended normally) */
	L23_CALL_WAITING,      /* a second caller while the first call is active */
	L23_CALL_WAITING_HELD, /* a second caller while the first call is held */
	L23_CALL_TWO,          /* active call with another party held */
	L23_CALL_JOINING,      /* waiting for a BuildMPTY result */
	L23_CALL_CONFERENCE,   /* network confirmed both legs joined */
	L23_CALL_LOST,         /* the radio link of the connected calls failed and a cell is looked
	                        * for: next the state before, or ENDED. Only hanging up is
	                        * possible; it ends all calls */
	L23_CALL_DIALING_HELD, /* a second number is being called while the first call is held */
	L23_CALL_ALERTING_HELD, /* the second number's phone rings; the first call is held */
};

/* From CC to l23_call.c, next to layer23's MNCC messages: the radio link of an active call. */
enum {
	L23_MNCC_LINK_LOST = 0x7F01,
	L23_MNCC_LINK_BACK = 0x7F02,
};

struct l23_call {
	uint8_t state;   /* enum l23_call_state */
	uint8_t dir;     /* 0: outgoing, 1: incoming */
	uint8_t cause;   /* of an ended or ending call: the GSM 04.08 cause value the network or the
	                  * stack gave, 0 when none */
	uint8_t inband;  /* ALERTING, ALERTING_HELD: the network sends the ringing tone itself, on the
	                  * open channel */
	char number[L23_NUMBER_MAX + 1]; /* the other party: "+" or "0-" and the digits; "" when
	                                  * anonymous or none */
};

/* osmo_l23_call_init() runs in layer23's thread, from the L1CTL transport's layer2_open(), once
 * the app has chosen its MNCC handler. */
void osmo_l23_call_init(void);

/* The call now. 0, or -ENOTCONN when no app runs. */
int osmo_l23_call_status(struct l23_call *out);

/* Voice call to a number, also while the only other call is held: digits, and a leading + (international), * # and spaces as dialled.
 * 0: queued for layer23's thread (the call's progress is in the status); -ENOTCONN: no app runs;
 * -EINVAL: not a number; -EBUSY: the queue is full, or another call
 * isn't held; -EACCES, -EAGAIN: osmo_l23_fdn_check(). */
int osmo_l23_call_dial(const char *number);

/* Without registration, only emergency numbers, on any cell: also when the network refused the
 * card. -ENETUNREACH otherwise. */
int osmo_l23_call_dial_limited(const char *number);

/* Only when no card answers or the card failed: the device's emergency numbers, on any cell.
 * -ENETUNREACH otherwise. */
int osmo_l23_call_dial_no_sim(const char *number);

/* Answer the incoming call; end the active or alerting call; reject the incoming call. */
int osmo_l23_call_answer(void);
int osmo_l23_call_hangup(void);
int osmo_l23_call_reject(void);

/* Forget an ended call (L23_CALL_ENDED becomes L23_CALL_NONE): what the UI asks once it showed
 * how the call ended. */
int osmo_l23_call_clear(void);

/* DTMF tones during a call: digits, * and #. */
int osmo_l23_call_dtmf(const char *digits);
int osmo_l23_call_hold(void);
int osmo_l23_call_retrieve(void);
int osmo_l23_call_join(void);
