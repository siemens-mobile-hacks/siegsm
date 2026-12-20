/* SPDX-License-Identifier: MIT */
/*
 * The modulator's set-up from the phone's EEPROM (doc/hw/gsm-l1-calibration.md, "The modulator"):
 * EELITE 65 carries the words of the DSP's MODU_INIT, a pair of I/Q offsets per band and the
 * amplitudes common to the bands (dsp_modu_init A0A74CAC). Pure: no hardware, no globals.
 */
#pragma once

#include "l1_agc.h" /* struct l1_agc_src: a block as l1_find_blocks() finds it */

#define L1_MODU_BLOCK_ID 65u  /* EELITE, version 6 */
#define L1_MODU_VERSION  6u
#define L1_MODU_SIZE     0x18u /* 12 u16 */
#define L1_MODU_WORDS    9u   /* MODU_INIT's parameters */

/* 0 when the block is present with the stock's version and size, else -ENOENT or -EINVAL. */
int l1_modu_check(const struct l1_agc_src *b);

/*
 * MODU_INIT's words for a band (L1HW_RF_GSM900..L1HW_RF_GSM850; any other value takes the default
 * pair, as the stock's does): IOFFS, QOFFS, IAMP, QAMP, GMSK_FREQ, DUMMY, IQ_SETUP, UNK8, final constant.
 * The sixth and ninth words follow the transmitter (gsm-l1-calibration.md fact 41 and addendum).
 */
void l1_modu_params(const uint8_t block[L1_MODU_SIZE], unsigned int band, bool iq_setup,
        enum l1hw_rf_tx_layout layout, uint16_t params[L1_MODU_WORDS]);
