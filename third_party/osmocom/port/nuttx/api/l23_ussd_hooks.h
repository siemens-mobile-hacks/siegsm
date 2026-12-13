/* SPDX-License-Identifier: MIT */
/* Private interface between the layer23 SS transaction and the phone bridge. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct gsm_trans;
struct osmocom_ms;
int l23_ussd_begin(struct osmocom_ms *ms, const char *code, struct gsm_trans **session);
int l23_ussd_continue(struct gsm_trans *trans, const char *reply);
void l23_ussd_closed(struct gsm_trans *trans);
bool l23_ussd_received(struct gsm_trans *trans, uint8_t dcs, const uint8_t *data,
        size_t bytes, bool prompt);
