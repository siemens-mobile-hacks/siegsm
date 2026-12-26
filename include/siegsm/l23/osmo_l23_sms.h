/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct siegsm_sms_data;

/* Stack callbacks run on the layer23 thread. Incoming text must be stored before
 * returning success. Completion reports RP cause, 0 on ACK, or a negative errno. */
typedef int (*l23_sms_receive_fn)(const uint8_t *sca, size_t sca_len,
        const uint8_t *tpdu, size_t bytes);
typedef void (*l23_sms_result_fn)(uint32_t id, int result);

typedef bool (*l23_sms_allowed_fn)(void);

void osmo_l23_sms_init(void);
void osmo_l23_sms_callbacks(l23_sms_receive_fn receive, l23_sms_result_fn result,
        l23_sms_allowed_fn allowed);
/* 0: queued, the result callback follows; -EACCES, -EAGAIN: osmo_l23_fdn_check(). */
int osmo_l23_sms_send(uint32_t id, const char *number, const struct siegsm_sms_data *data);

/* Tells the network that there is room for messages again (RP-SMMA), after a receive callback
 * refused one for lack of it. 0 once queued: a failed one is repeated once, 30 s later. A send
 * waits for it. */
int osmo_l23_sms_memory_available(void);

/* Adapter hooks for gsm411_sms.c. */
struct gsm_sms;
void osmo_l23_sms_report(struct gsm_sms *sms, uint8_t cause);
int osmo_l23_sms_deliver(const uint8_t *sca, size_t sca_len, const uint8_t *tpdu, size_t bytes);
