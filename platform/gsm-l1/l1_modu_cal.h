/* SPDX-License-Identifier: MIT */
/*
 * The modulator's set-up from the phone's EEPROM (doc/hw/gsm-l1-calibration.md, "The modulator"):
 * EELITE 65 carries the words of the DSP's MODU_INIT, a pair of I/Q offsets per band and the
 * amplitudes common to the bands (dsp_modu_init A0A74CAC). Pure: no hardware, no globals.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define L1_MODU_BLOCK_ID 65u  /* EELITE, version 6 */
#define L1_MODU_VERSION  6u
#define L1_MODU_SIZE     0x18u /* 12 u16 */
#define L1_MODU_WORDS    9u   /* MODU_INIT's parameters */

struct l1_modu_src {
	const uint8_t *data;
	uint32_t size;
	uint8_t version;
	bool found;
};

/* 0 when the block is present with the stock's version and size, else -ENOENT or -EINVAL. */
int l1_modu_check(const struct l1_modu_src *b);

/*
 * MODU_INIT's words for a band (HAL_RF_GSM900..HAL_RF_GSM850; any other value takes the default
 * pair, as the stock's does): IOFFS, QOFFS, IAMP, QAMP, GMSK_FREQ, DUMMY 21, IQ_SETUP, UNK8, 8.
 */
void l1_modu_params(const uint8_t block[L1_MODU_SIZE], unsigned int band, bool iq_setup,
        uint16_t params[L1_MODU_WORDS]);
