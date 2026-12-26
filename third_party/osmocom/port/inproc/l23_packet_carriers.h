/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdint.h>

#include <osmocom/bb/common/sysinfo.h>
#include <osmocom/gprs/rlcmac/csn1_defs.h>
#include <siegsm/l23/osmo_l1ctl_inproc.h>

/* The IMMEDIATE ASSIGNMENT's hopping sequence, with its Mobile Allocation; len 0: it doesn't hop. */
void l23_packet_first_carriers(uint8_t hsn, const uint8_t *alloc, uint8_t len);

/* The carriers and the training sequence of a packet assignment's Frequency Parameters (TS 44.060 12.8),
 * in the cell si with the BCCH carrier arfcn. si13: NULL when it wasn't received. -EINVAL: they can't be
 * told, and a is undefined. */
int l23_packet_carriers(const struct gsm48_sysinfo *si, uint16_t arfcn, const SI13_RestOctets_t *si13,
                        const Frequency_Parameters_t *f, struct osmo_l1ctl_packet_assignment *a);
