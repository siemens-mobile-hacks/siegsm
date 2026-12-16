/* SPDX-License-Identifier: MIT */
/*
 * The transmit power at run time (l1_internal.h): the phone's transmit calibration, the level the
 * bursts take, and each transmitting frame's ramp, written to the TPU's ramp RAM at the frame start
 * as the stock writes it (doc/hw/gsm-l1-calibration.md facts 30-38).
 */
#include <errno.h>
#include <string.h>

#include <board.h>
#include <hal/gpio.h>
#include <hal/rf.h>
#include <hal/tpu.h>
#include <platform/gsm_l1.h>
#include <platform/power.h>

#include "eelite.h"
#include "l1_agc.h"
#include "l1_internal.h"
#include "l1_txpwr.h"

_Static_assert(EELITE_INLINE_MAX == 16u, "l1_find_blocks() copies 16 bytes");
_Static_assert(HAL_TPU_RAMP_STEPS == L1_TXPWR_RAMP, "a ramp is 16 values");

#define STEP_FRAMES 13u /* 2 dB every 60 ms (3GPP TS 45.008 4.7) */

static struct l1_txpwr_cal cal;
static uint8_t tx_copy[L1_TX_BLOCKS][EELITE_INLINE_MAX];
static unsigned int battery_raw; /* the monitor's own state; the stock starts it at 0 */
static volatile uint8_t battery_state;
/* The board temperature's monitor (fact 33), held at its start, 0, while temp_status isn't OK. */
static unsigned int temp_raw;
static volatile uint8_t temp_state;
static volatile int16_t temp_dk;
static volatile uint8_t temp_status = GSM_L1_TEMP_NOT_READ;
static struct {
	bool armed;
	uint16_t up[L1_TXPWR_RAMP], down[L1_TXPWR_RAMP];
} next_ramp;

int l1_tx_check(unsigned int *bad_block_id) {
	struct l1_agc_src src[L1_TX_BLOCKS];
	uint8_t copy[L1_TX_BLOCKS][EELITE_INLINE_MAX];
	unsigned int bad = 0;
	int ret;

	l1_find_blocks(l1_tx_block_id, L1_TX_BLOCKS, src, copy);
	ret = l1_tx_cal_check(src, &bad);
	*bad_block_id = ret < 0 ? l1_tx_block_id[bad] : 0;
	return ret;
}

void l1_tx_load(void) {
	struct l1_agc_src src[L1_TX_BLOCKS];
	unsigned int bad;

	battery_raw = 0;
	battery_state = 0;
	temp_raw = 0;
	temp_state = 0;
	temp_dk = 0;
	temp_status = GSM_L1_TEMP_NOT_READ;
	next_ramp.armed = false;
	l1_find_blocks(l1_tx_block_id, L1_TX_BLOCKS, src, tx_copy);
	if (l1_txpwr_parse(src, &cal, &bad) != 0) {
		hal_rf_am_loop(NULL);
		return;
	}
	hal_rf_am_loop((const uint16_t (*)[2])cal.am_loop);
}

/* The set (fact 35): set 1 with the slider's state 1 (keypad.md fact 15) and RF_ANT_DET low. */
static bool ant_det(void) {
#ifdef FW89_GPIO_RF_ANT_DET
	return fw89_board_has_gpio(FW89_GPIO_RF_ANT_DET) && hal_gpio_read(FW89_GPIO_RF_ANT_DET);
#else
	return false;
#endif
}

static uint8_t tx_set(bool ant) {
#if defined(FW89_GPIO_OPEN_CLOSE_SW1) && defined(FW89_GPIO_OPEN_CLOSE_SW2)
	return cal.two_sets && !ant && fw89_board_has_gpio(FW89_GPIO_OPEN_CLOSE_SW1) &&
	       fw89_board_has_gpio(FW89_GPIO_OPEN_CLOSE_SW2) && hal_gpio_read(FW89_GPIO_OPEN_CLOSE_SW2) &&
	       !hal_gpio_read(FW89_GPIO_OPEN_CLOSE_SW1);
#else
	(void)ant;
	return 0;
#endif
}

void l1_tx_param(uint8_t pcl) {
	l1.dm_power = pcl & 0x1Fu;
	if (!l1.dm) {
		l1.tx_level = l1.dm_power;
		l1.tx_stepping = false;
	}
}

void l1_tx_dm_start(void) {
	l1.tx_level = l1.dm_power;
	l1.tx_stepping = false;
}

void l1_tx_frame(uint32_t fn) {
	uint8_t band = l1.dm ? l1.dm_carrier.band : l1.cell.band;

	if (!l1.dm || l1_txpwr_pcl(band, l1.tx_level) == l1_txpwr_pcl(band, l1.dm_power)) {
		l1.tx_stepping = false;
		return;
	}
	if (!l1.tx_stepping) {
		if (!l1_report_period_start(fn))
			return;
		l1.tx_stepping = true;
		l1.tx_step_wait = 0;
	}
	if (l1.tx_step_wait-- != 0)
		return;
	l1.tx_level = l1_txpwr_toward(band, l1.tx_level, l1.dm_power);
	l1.tx_step_wait = STEP_FRAMES - 1u;
}

bool l1_tx_window(struct gsm_l1_channel c) {
	struct l1_txpwr_ramp r;
	bool ant = ant_det();
	struct l1_txpwr_cond cond = {
	        tx_set(ant), temp_state, battery_state, ant, l1_txpwr_channel(c.band, c.arfcn)};

	if (!l1_tx_allowed ||
	        l1_txpwr_ramp(&cal, c.band, l1_txpwr_pcl(c.band, l1.tx_level), &cond, &r) != 0)
		return false;
	memcpy(next_ramp.up, r.up, sizeof(r.up));
	memcpy(next_ramp.down, r.down, sizeof(r.down));
	next_ramp.armed = true;
	return true;
}

void l1_tx_frame_ramp(void) {
	if (!next_ramp.armed)
		return;
	hal_tpu_ramp(next_ramp.up, next_ramp.down);
	next_ramp.armed = false;
}

void l1_tx_battery(int mv) {
	if (!cal.ok)
		return;
	battery_raw = l1_txpwr_monitor(battery_raw, mv, &cal.thresh[3]);
	battery_state = L1_TXPWR_STATE(battery_raw);
}

/* Block 15's temperature thresholds as the stock's registration takes them (A01AEE50). */
static bool thresh_ok(const uint16_t thr[3]) {
	return thr[1] > thr[0] && thr[1] - thr[0] > 2 * thr[2];
}

void l1_tx_temperature(int err, int dk) {
	uint8_t status;

	if (err == 0)
		temp_dk = (int16_t)dk;
	if (!cal.ok || !thresh_ok(&cal.thresh[0]))
		status = GSM_L1_TEMP_BAD_THRESH;
	else if (err == -ENOENT)
		status = power_temperature_status() == POWER_TEMP_NO_CALIBRATION ? GSM_L1_TEMP_NO_CAL
		                                                                 : GSM_L1_TEMP_NO_TABLE;
	else if (err < 0)
		status = temp_status == GSM_L1_TEMP_OK ? GSM_L1_TEMP_OK : GSM_L1_TEMP_ADC;
	else
		status = GSM_L1_TEMP_OK;
	temp_status = status;
	if (status != GSM_L1_TEMP_OK) {
		temp_raw = 0;
		temp_state = 0;
		return;
	}
	if (err == 0) {
		temp_raw = l1_txpwr_monitor(temp_raw, dk, &cal.thresh[0]);
		temp_state = L1_TXPWR_STATE(temp_raw);
	}
}

void l1_tx_temp_info(int16_t *dk, uint8_t *state, uint8_t *status) {
	*dk = temp_dk;
	*state = temp_state;
	*status = temp_status;
}
