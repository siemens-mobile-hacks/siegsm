/* SPDX-License-Identifier: MIT */
/* The packet identity and key on the SIM: EF-LOCIGPRS and EF-KcGPRS (l23_gprs_sim.c). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <osmocom/bb/common/ms.h>

void osmo_l23_gprs_sim_attached(struct osmocom_ms *ms);
/* The registration's state, as in ms->subscr.gprs, goes to the card if it changed. */
void osmo_l23_gprs_sim_store(struct osmocom_ms *ms);
/* The key's sequence number for the next request, 7 for none. */
uint8_t osmo_l23_gprs_sim_cksn(void);
void osmo_l23_gprs_sim_forget_key(struct osmocom_ms *ms);
/* GMM's authentication, answered by modem_gmm_gmmreg_sim_auth_rsp() (patches/modem-registration.patch) */
int osmo_l23_gprs_sim_authenticate(struct osmocom_ms *ms, uint8_t key_seq, const uint8_t *rand);
