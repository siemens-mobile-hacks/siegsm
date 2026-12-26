/* SPDX-License-Identifier: MIT */
/* Where the phone is registered for packet data, and for calls through it (l23_gprs_area.c). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/gprs/gmm/gmm_prim.h>

/* An attach ended, or the registration did. Called by l23_gprs_retry.c, after its own part. */
void osmo_l23_gprs_area_attached(struct osmocom_ms *ms);
void osmo_l23_gprs_area_attach_failed(struct osmocom_ms *ms, uint8_t cause);
void osmo_l23_gprs_area_detached(struct osmocom_ms *ms, uint8_t cause);
/* A block of the serving cell, whose system information may have changed. */
void osmo_l23_gprs_area_cell(struct osmocom_ms *ms);
/* The packet channel is released: nothing is left to send. */
void osmo_l23_gprs_area_sent(struct osmocom_ms *ms);
void osmo_l23_gprs_area_sim_attached(struct osmocom_ms *ms);
/* The SIM is gone or GSM is switched off: before the detach. */
void osmo_l23_gprs_area_sim_removed(struct osmocom_ms *ms);

/* modem/gmm.c's (patches/modem-registration.patch) */
enum osmo_gprs_gmm_attach_type osmo_l23_gprs_attach_type(const struct osmocom_ms *ms);
enum osmo_gprs_gmm_detach_ms_type osmo_l23_gprs_detach_type(void);

/* gsm48_mm.c's (patches/mobile-combined-update.patch). MM is about to update its location. True: GMM
 * does it; MM hears of it by a siegsm_mm_gprs_ call. periodic: MM is registered here and T3212 expired. */
bool osmo_l23_gprs_updates_mm(struct osmocom_ms *ms, bool periodic);
/* MM is about to detach the IMSI. True: GMM's detach does. */
bool osmo_l23_gprs_detaches_mm(struct osmocom_ms *ms);
