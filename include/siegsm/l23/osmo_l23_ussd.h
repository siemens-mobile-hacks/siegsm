/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define L23_USSD_CODE 33  /* digits, * and #, including space for NUL */
#define L23_USSD_TEXT 549 /* UTF-8 including NUL */

/* The stack thread reports intermediate prompts (more), then exactly one
 * final result for each accepted session. Text is valid during the callback.
 * Status is zero or negative errno, including -ETIMEDOUT and -ECANCELED. */
typedef void (*l23_ussd_result_fn)(uint32_t id, int status, const char *text, bool more);
void osmo_l23_ussd_callback(l23_ussd_result_fn result);

/* Zero means queued; -EACCES and -EAGAIN for a new session are osmo_l23_fdn_check()'s. Use the same nonzero ID for replies and cancellation. */
int osmo_l23_ussd_send(uint32_t id, const char *code);
int osmo_l23_ussd_reply(uint32_t id, const char *text);
int osmo_l23_ussd_cancel(uint32_t id);
void osmo_l23_ussd_init(void);
