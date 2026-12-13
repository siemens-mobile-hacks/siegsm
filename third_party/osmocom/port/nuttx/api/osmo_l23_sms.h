/* SPDX-License-Identifier: MIT */
#pragma once

#include <stddef.h>
#include <stdint.h>

struct siegsm_sms_data;

/* Stack callbacks run on the layer23 thread. Incoming text must be stored before
 * returning success. Completion reports RP cause, 0 on ACK, or a negative errno. */
typedef int (*l23_sms_receive_fn)(const char *number, uint32_t time, uint8_t dcs, uint8_t udl,
        const uint8_t *data, size_t bytes);
typedef void (*l23_sms_result_fn)(uint32_t id, int result);

void osmo_l23_sms_init(void);
void osmo_l23_sms_callbacks(l23_sms_receive_fn receive, l23_sms_result_fn result);
int osmo_l23_sms_send(uint32_t id, const char *number, const struct siegsm_sms_data *data);

/* Adapter hooks for gsm411_sms.c. */
struct gsm_sms;
void osmo_l23_sms_report(struct gsm_sms *sms, uint8_t cause);
int osmo_l23_sms_deliver(const struct gsm_sms *sms, const uint8_t *data, size_t bytes);
