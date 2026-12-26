/* SPDX-License-Identifier: MIT */
/* When the phone attaches for GPRS and activates its PDP contexts (l23_gprs_retry.c). Called by
 * the modem app's glue (patches/modem-packet-attach.patch, modem-gmm-results.patch,
 * modem-pdp-results.patch) and by l23_gprs.c. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <osmocom/bb/common/ms.h>

struct gprs_gmm_entity;

/* The last check before an attach. False: not now; a timer calls modem_gprs_attach_if_needed()
 * again when it is due. True only inside that call: an attach may end the TLLI's RLC/MAC and LLC
 * entities, so it never starts from within one of their callbacks. */
bool osmo_l23_gprs_attach_due(struct osmocom_ms *ms);

/* GMM's results. A cause is a GMM cause (TS 24.008 10.5.5.14), 0 if none was given. */
void osmo_l23_gprs_attached(struct osmocom_ms *ms);
void osmo_l23_gprs_attach_failed(struct osmocom_ms *ms, uint8_t cause);
void osmo_l23_gprs_detached(struct osmocom_ms *ms, bool reattach, uint8_t cause);

/* SM's results. A cause is an SM cause (TS 24.008 10.5.6.6), 0 for the phone's own reasons. */
void osmo_l23_gprs_pdp_active(struct osmocom_ms *ms);
void osmo_l23_gprs_pdp_failed(struct osmocom_ms *ms, uint8_t cause);
/* The user chose another access point: at once, whatever the network said to the last one. */
void osmo_l23_gprs_apn_changed(struct osmocom_ms *ms);

/* For l23_gprs_area.c. Packet service is neither ended for this SIM nor forbidden here. */
bool osmo_l23_gprs_allowed(const struct osmocom_ms *ms);
/* The next attach is some seconds away. */
bool osmo_l23_gprs_attach_waits(void);
/* No packet service in the serving cell's location area, for a day at most. */
void osmo_l23_gprs_forbid_area(struct osmocom_ms *ms);
/* A routing area update was accepted. */
void osmo_l23_gprs_updated(struct osmocom_ms *ms);
void osmo_l23_gprs_keep_identity(struct osmocom_ms *ms, const struct gprs_gmm_entity *g);

/* The SIM is gone, or GSM is switched off. */
void osmo_l23_gprs_sim_removed(struct osmocom_ms *ms);
/* The serving cell's system information may have changed. */
void osmo_l23_gprs_cell(struct osmocom_ms *ms);
