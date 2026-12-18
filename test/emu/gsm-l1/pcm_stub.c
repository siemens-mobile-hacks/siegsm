/* SPDX-License-Identifier: MIT */
/*
 * The PCM output (platform/dsp/pcm.c) needs NuttX; on os/bare the layer-1 test links this in its
 * place, so dsp_init() boots the DSP without it. The MIDI player and the battery and board
 * temperature readings need NuttX too: here there are none, and layer 1 takes the fallbacks it
 * takes on a phone without them (the battery and temperature states 0, the AFC's fixed start).
 */
#include <errno.h>
#include <stdbool.h>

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
