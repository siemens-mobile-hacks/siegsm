/* SPDX-License-Identifier: MIT */
/*
 * The PCM output (platform/dsp/pcm.c) needs NuttX; on os/bare the layer-1 test links this in its
 * place, so dsp_init() boots the DSP without it. The MIDI player and the battery and board
 * temperature readings need NuttX too: here there are none, and layer 1 takes the fallbacks it
 * takes on a phone without them (the battery and temperature states 0, the AFC's fixed start).
 * Nor is there flashmap's EEPROM window: the AFC's EEFULL save is refused, as on a phone with the
 * flash frozen. printf goes to the polled UART.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

#include <bare.h>
#include <hal/cfi.h>
#include <platform/flashmap.h>

#include <hal/pmic_audio.h>
#include <platform/audio_route.h>
#include <platform/power.h>

/* No players, so no routing script (platform/dsp/routing.c): the PMIC's audio start-up only. */
int audio_route_init(void) {
	return hal_pmic_audio_init();
}

int dsp_pcm_init(void) {
	return 0;
}

bool dsp_pcm_running(void) {
	return false;
}

bool dsp_pcm_direct_active(void) {
	return false;
}

int dsp_midi_init(void) {
	return 0;
}

bool dsp_midi_running(void) {
	return false;
}

int power_battery_read(struct power_battery *bat) {
	(void)bat;
	return -ENODEV;
}

int power_temperature_read(struct power_temperature *t) {
	(void)t;
	return -ENODEV;
}

enum power_temperature_status power_temperature_status(void) {
	return POWER_TEMP_NO_CALIBRATION;
}

int flashmap_eeprom_hold(bool on) {
	(void)on;
	return HAL_CFI_ERR_REFUSED;
}

int flashmap_eeprom_open(uint32_t rec, uint32_t rec_len, uint32_t state) {
	(void)rec;
	(void)rec_len;
	(void)state;
	return HAL_CFI_ERR_REFUSED;
}

int flashmap_eeprom_word(uint32_t addr, uint16_t value) {
	(void)addr;
	(void)value;
	return HAL_CFI_ERR_REFUSED;
}

int flashmap_eeprom_program(uint32_t addr, const void *src, uint32_t len) {
	(void)addr;
	(void)src;
	(void)len;
	return HAL_CFI_ERR_REFUSED;
}

int flashmap_eeprom_close(void) {
	return 0;
}

struct eefull_ops;

int eefull_write(const uint8_t *region, uint32_t size, uint32_t id, uint32_t offset,
        const uint8_t *src, uint32_t len, const struct eefull_ops *ops, int *op_err) {
	(void)region;
	(void)size;
	(void)id;
	(void)offset;
	(void)src;
	(void)len;
	(void)ops;
	*op_err = HAL_CFI_ERR_REFUSED;
	return -EACCES;
}

int printf(const char *fmt, ...) {
	va_list ap;

	va_start(ap, fmt);
	bare_vprintf(fmt, ap);
	va_end(ap);
	return 0;
}
