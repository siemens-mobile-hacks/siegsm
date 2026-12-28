/* SPDX-License-Identifier: MIT */
/* The SGOLD2's transmit calibration (l1_txpwr.h includes this file). */
#pragma once

#include <stdint.h>

#include "l1_agc.h"

/*
 * The transmit calibration (gsm-l1-calibration.md facts 18-23, 30): EELITE 1-3 (APC DAC tables, GSM
 * 900, DCS 1800, PCS 1900; 0x334 or 0x19A bytes), 4 (GSM 850's, optional: without it that band
 * doesn't transmit), 5 (PCL to ramp profile), 6 (ramp profiles), 7 (channel corrections), 15
 * (correction thresholds), all version 'K', and 27 (the transceiver's AM loop, version 1), which the
 * S68's HD155165BP doesn't have: it has one set, no 28 and no GSM 850 (board-s68.md).
 * Transmitting is allowed only when all are present with the stock's sizes and every profile
 * block 5 names for the three bands is in block 6. 0, else -ENOENT or -EINVAL with *bad the
 * index of the block at fault in l1_tx_block_id.
 */
#define L1_TX_BLOCKS 10u
#define L1_TXPWR_CORRECTS_FALL false
extern const uint16_t l1_tx_block_id[L1_TX_BLOCKS];
int l1_tx_cal_check(const struct l1_agc_src src[L1_TX_BLOCKS], unsigned int *bad);
