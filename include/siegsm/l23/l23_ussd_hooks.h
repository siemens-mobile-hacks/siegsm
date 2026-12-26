/* SPDX-License-Identifier: MIT */
/* Private interface between the layer23 SS transaction and the phone bridge. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct gsm_trans;
struct osmocom_ms;
/* phase_1: as processUnstructuredSS-Data. */
int l23_ussd_begin(struct osmocom_ms *ms, const char *code, bool phase_1, struct gsm_trans **session);
/* A component in FACILITY, or in RELEASE COMPLETE with a cause unless it is 0. The latter frees the
 * transaction, whatever it returns. */
int l23_ussd_component(struct gsm_trans *trans, const uint8_t *component, size_t bytes);
int l23_ussd_release(struct gsm_trans *trans, uint8_t cause, const uint8_t *component, size_t bytes);

void l23_ussd_closed(struct gsm_trans *trans);
/* RELEASE COMPLETE without a component. */
void l23_ussd_released(struct gsm_trans *trans);
bool l23_ussd_received(struct gsm_trans *trans, uint8_t dcs, const uint8_t *data, size_t bytes);
bool l23_ussd_received_ia5(struct gsm_trans *trans, const uint8_t *data, size_t bytes);
/* The Facility and Cause IEs, or NULL, of a RELEASE COMPLETE, before anything else. */
void l23_ussd_refused(struct gsm_trans *trans, const uint8_t *facility, size_t bytes,
        const uint8_t *cause, size_t cause_bytes);
/* The Facility IE, or NULL, of a REGISTER or a FACILITY. False when it is no invocation but an
 * answer to our own request; otherwise the transaction may be gone. */
bool l23_ussd_invoked(struct gsm_trans *trans, const uint8_t *data, size_t bytes, bool opens);
