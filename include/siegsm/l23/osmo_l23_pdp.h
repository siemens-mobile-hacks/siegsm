/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Follow-ups of a PDP context when its TUN comes up (osmo_tun.c): the first DNS server of its PCO
 * (3GPP TS 24.008 10.5.6) goes to the platform's resolver (osmo_l23_pdp_dns(), for every context
 * libosmo-gprs's SM has), and the SNDCP segment size is capped (osmo_l23_pdp_sndcp()).
 */
void osmo_l23_pco_dns(const uint8_t *pco, uint8_t len);
void osmo_l23_pdp_dns(void);
void osmo_l23_pdp_sndcp(void);

#ifdef __cplusplus
}
#endif
