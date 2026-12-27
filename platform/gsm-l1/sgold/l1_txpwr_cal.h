/* SPDX-License-Identifier: MIT */
/* The SGOLD's transmit calibration (l1_txpwr.h includes this file). */
#pragma once

#include <stdint.h>

#include "l1_agc.h"

/*
 * The transmit calibration (gsm-l1-sgold.md, "Transmit power"): EELITE 1, 2, 167 and 230 (APC DAC
 * tables, GSM 900, DCS 1800, PCS 1900 and GSM 850; a band without one doesn't transmit), 300 and
 * 301 (the Hitachi chips' power map and ramps) or 302 and 303 (the PMB6270's), and 297 (channel
 * corrections). 0, else -ENOENT or -EINVAL with *bad the index of the block at fault in
 * l1_tx_block_id.
 */
#define L1_TX_BLOCKS 9u
#define L1_TXPWR_CORRECTS_FALL true /* the channel correction moves the falling ramp's first level too */
extern const uint16_t l1_tx_block_id[L1_TX_BLOCKS];
int l1_tx_cal_check(const struct l1_agc_src src[L1_TX_BLOCKS], unsigned int *bad);
