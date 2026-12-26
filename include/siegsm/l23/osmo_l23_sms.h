/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct siegsm_sms_data;

/* Stack callbacks run on the layer23 thread. Incoming text must be stored before
 * returning 0. -ENOSPC refuses it for lack of room: the network holds messages back until
 * osmo_l23_sms_memory_available(). Any other error is RP cause 111. Completion reports RP cause, 0 on ACK, or a negative errno. */
typedef int (*l23_sms_receive_fn)(const uint8_t *sca, size_t sca_len,
        const uint8_t *tpdu, size_t bytes);
typedef void (*l23_sms_result_fn)(uint32_t id, int result);

typedef bool (*l23_sms_allowed_fn)(void);

void osmo_l23_sms_init(void);
void osmo_l23_sms_callbacks(l23_sms_receive_fn receive, l23_sms_result_fn result,
        l23_sms_allowed_fn allowed);
/* 0: queued, the result callback follows; -EACCES, -EAGAIN: osmo_l23_fdn_check(). A message that
 * fails is sent up to twice more, marked as a repeat, before the result, unless the network's cause
 * says that it is of no use. Give the next part of a long message from the result callback: its
 * connection waits for it five seconds. */
int osmo_l23_sms_send(uint32_t id, const char *number, const struct siegsm_sms_data *data);
/* The TP-MR used last, as the SIM keeps it (EF-SMSS), or -1: the SIM has none or isn't read yet, and
 * the application keeps its own. Give each new part the next one, modulo 256. */
int osmo_l23_sms_last_reference(void);
/* TP-VP (TS 23.040 9.2.3.12.1) for siegsm_sms_data: the SIM's (EF-SMSP), or the longest. */
uint8_t osmo_l23_sms_validity(void);

/* Tells the network that there is room for messages again (RP-SMMA), after a receive callback
 * refused one for lack of it. 0 once queued: a failed one is repeated once, 30 s later. A send
 * waits for it. */
int osmo_l23_sms_memory_available(void);

/* Adapter hooks for gsm411_sms.c. */
struct gsm_sms;
void osmo_l23_sms_report(struct gsm_sms *sms, uint8_t cause);
bool osmo_l23_sms_repeated(const struct gsm_sms *sms);   /* TP-RD */
uint8_t osmo_l23_sms_rp_ref(const struct gsm_sms *sms);  /* RP-MR, another at each transmission */
bool osmo_l23_sms_more(const struct gsm_sms *sms);       /* a part of a long message, not the last */
/* The centre has the message from an earlier attempt: TP-FCS C5 for a repeated one. */
bool osmo_l23_sms_duplicate(const struct gsm_sms *sms, uint8_t fcs);
int osmo_l23_sms_deliver(const uint8_t *sca, size_t sca_len, const uint8_t *tpdu, size_t bytes);
/* A message for the SIM itself, before osmo_l23_sms_deliver(). true: it is answered with
 * osmo_l23_sms_answer(), when the card has answered. */
struct gsm_trans;
bool osmo_l23_sms_download(struct gsm_trans *trans, uint8_t ref, const uint8_t *sca, size_t sca_len,
        const uint8_t *tpdu, size_t bytes);
/* gsm411_sms.c: RP-ACK (cause 0) or RP-ERROR, with an SMS-DELIVER-REPORT unless n is 0. */
int osmo_l23_sms_answer(struct gsm_trans *trans, uint8_t ref, uint8_t cause, const uint8_t *report,
        size_t n);
/* The card's answer: the ENVELOPE's SW1 and the data of its GET RESPONSE. From any thread. */
void osmo_l23_sms_downloaded(uint8_t sw1, const uint8_t *data, size_t n);
