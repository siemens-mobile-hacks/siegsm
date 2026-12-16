/* SPDX-License-Identifier: MIT */
/*
 * The HD155153NP transceiver (doc/hw/gsm-l1-rf.md), and the S68's HD155165BP with the stock S68's
 * values where they differ (doc/hw/board-s68.md facts 73-77). It has no registers on the ARM bus: the TPU
 * strobes 24-bit telegrams to it (hal/tpu.h). The receive channel telegram is computed from the
 * band and the ARFCN, as from the stock's table (fact 6); the transmit one from the receive one
 * (fact 7). One user: platform/gsm-l1 (and the HAL tests).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* GSM900 0-124, E-GSM 975-1023, DCS1800 512-885, PCS1900 512-810 and GSM850 128-251, in this
 * order: the stock's scan order (gsm-l1.md fact 13). */
#define HAL_RF_CHANNELS 971u

enum hal_rf_band {
	HAL_RF_GSM900,
	HAL_RF_DCS1800,
	HAL_RF_PCS1900,
	HAL_RF_GSM850,
	HAL_RF_BANDS
};

/* A channel by scan index, 0..HAL_RF_CHANNELS-1. */
struct hal_rf_channel {
	uint8_t band;
	uint16_t arfcn;
};
struct hal_rf_channel hal_rf_channel(unsigned int index);
/* The scan index of a channel; HAL_RF_CHANNELS if the band or the ARFCN is not one of the four
 * bands' (the same numbers name a DCS1800 and a PCS1900 channel, so the band is needed). */
unsigned int hal_rf_index(uint8_t band, uint16_t arfcn);

/* Downlink frequency in Hz. */
uint32_t hal_rf_downlink_hz(uint8_t band, uint16_t arfcn);

/* R1's MODE field (bits 20:19): the stock's receive windows use 0 and its monitors 3. */
#define HAL_RF_MODE_RX 0u
#define HAL_RF_MODE_MONITOR 3u

/* Telegrams, as hal_tpu_slot() takes them: value << 3 | register address. */
/* R1 for receiving a channel: band, divider, RECEIVE and the stock's TX_OFFSET ranges (fact 6). */
uint32_t hal_rf_receive(uint8_t band, uint16_t arfcn, unsigned int mode);
/*
 * R1 for transmitting on it: RECEIVE clear and the synthesiser at the uplink frequency + 80 MHz,
 * or + 82 MHz where the receive telegram sets TX_OFFSET (facts 6, 7: DCS 512 = 0x008BDE, DCS 700
 * = 0x048EF6, GSM900 30 = 0x09881).
 */
uint32_t hal_rf_transmit(uint8_t band, uint16_t arfcn);

/* R3 as the stock sends it 170 us after the transmit R1 (T-EL71-IDLE 8.0924 s, 8.4109 s): the
 * register's meaning is unknown, the value is 0x3F81 on every transmit seen; the S68 sends 0x00
 * (one byte). The byte count is hal_rf_transmit_aux_bytes(). */
uint32_t hal_rf_transmit_aux(void);
unsigned int hal_rf_transmit_aux_bytes(void);

/*
 * Gain state (fact 11): bits 15:8 a signed residual (dB x 8), bits 7:6 the front-end range, bits
 * 5:0 the PGA step. HAL_RF_GAIN_INITIAL is the stock's start-up gain: range 1, step 15; on the
 * S68 range 2, step 22 (R2 0x16, board-s68.md fact 76).
 */
#define HAL_RF_GAIN(range, step) ((uint16_t)(((range) << 6) | (step)))
uint16_t hal_rf_gain_initial(void);
#define HAL_RF_GAIN_INITIAL hal_rf_gain_initial()
/* The monitor level (quarter dB) of the emulator's cell, -60 dBm, at HAL_RF_GAIN_INITIAL: 48 on
 * the EL71 and S75, 207 on the S68 (gsm-l1-rf.md fact 14; board-s68.md fact 76). Provisional
 * until the calibration blocks are read. */
int16_t hal_rf_level_ref(void);
#define HAL_RF_GAIN_RANGE(g) (((g) >> 6) & 3u)
#define HAL_RF_GAIN_STEP(g)  ((g) & 0x3Fu)
/* R2: FRONT_END from the range (0 -> 3, 1 -> 2, 2 -> 0) and the PGA step. */
uint32_t hal_rf_gain(uint16_t gain);
/* The gain telegram of a raw R2 value: bits 5:0 PGA step, bits 7:6 front end (fact 5). */
uint32_t hal_rf_gain_r2(uint8_t r2);

/* The RF init telegrams of gsm-l1-rf.md fact 8: R1 = 0, R5 = 0x000008, R6 sub-registers 0, 1, 2,
 * then 4-7 with the AM loop's calibration (hal_rf_am_loop()), then R7 = 0 (one byte): ten, the
 * stock's. Without the calibration R6 sub-register 4 goes without it and 5-7 not at all: seven. The
 * S68's are eight (board-s68.md fact 74). HAL_RF_INIT_TELEGRAMS is the most there are. */
#define HAL_RF_INIT_TELEGRAMS 10u
struct hal_rf_init_telegram {
	uint32_t telegram;
	unsigned int bytes;
};
/* The AM loop's four (a, b) pairs of EELITE 27 (gsm-l1-rf.md fact 25), or NULL: none. R6
 * sub-registers 5, 6, 7 and 4 carry pairs 0-3 in telegram bits 16:11 (a) and 19:17 (b). Not on the S68. */
#define HAL_RF_AM_LOOP_PAIRS 4u
void hal_rf_am_loop(const uint16_t pairs[HAL_RF_AM_LOOP_PAIRS][2]);
/* Fills slots[0..n) in the stock's order and returns n. */
unsigned int hal_rf_init_telegrams(struct hal_rf_init_telegram slots[HAL_RF_INIT_TELEGRAMS]);

/*
 * The radio's pins and rails (facts 1-3): T_OUT2, T_OUT3, T_OUT8 and RF_STR0 to the TPU, PM_RF2_EN
 * high, then the stock's supply writes RF_VOLTAGE 0x12, RF_ENABLE 0x01, RF_VOLTAGE 0x1A,
 * RF_ENABLE 0x03 (VRF1, then VRF2, at 2.85 V; VRF3's level 1 as the stock sets it). Returns 0 or a
 * negative errno.
 */
int hal_rf_board_init(void);
void hal_rf_board_stop(void);
