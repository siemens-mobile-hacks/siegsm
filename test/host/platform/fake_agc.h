/* SPDX-License-Identifier: MIT */
/*
 * A receiver with an easy calibration in place of l1_agc.c: the state is the gain's attenuation in
 * dB (negative ones too), a channel is received at -dBm x 8 = 900 - 8 state - 2 level, held to the
 * range of the real one, and a measurement moves the state to bring the level to 200 quarter dB.
 */
#include "l1_agc.h"
#include "l1_internal.h"

#define FAKE_REF 200

static bool fake_agc_on, fake_uncalibrated;
static uint16_t fake_gain[1024];
static struct {
	unsigned int n;
	struct gsm_l1_channel c;
	uint16_t used;
	int16_t level;
} fake_measured;

/* The level word (0x8A's and the monitors' unit) of a power received at a state. */
static inline int16_t fake_level(unsigned int power_x8, uint16_t state) {
	return (int16_t)((900 - 8 * (int16_t)state - (int)power_x8) / 2);
}

bool l1_agc_on(void) { return fake_agc_on; }
int l1_agc_status(unsigned int *bad) { (void)bad; return fake_uncalibrated ? -ENOENT : 0; }
uint16_t l1_agc_gain(struct gsm_l1_channel c) { return fake_gain[c.arfcn & 1023u]; }
uint16_t l1_agc_moved(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	(void)c;
	return (uint16_t)(used + (level - FAKE_REF) / 4);
}
uint16_t l1_agc_start(struct gsm_l1_channel c, uint16_t from) { return l1_agc_moved(c, from, FAKE_REF); }
uint16_t l1_agc_power(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	(void)c;
	int32_t power = 900 - 8 * (int16_t)used - 2 * level;

	return (uint16_t)(power < 0 ? 0 : power > L1_AGC_POWER_MAX ? L1_AGC_POWER_MAX : power);
}
uint8_t l1_agc_rxlev(int32_t power) {
	int32_t rxlev = 110 - (power + 7) / 8;
	return (uint8_t)(rxlev < 0 ? 0 : rxlev > 63 ? 63 : rxlev);
}
uint8_t l1_agc_measured(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	fake_measured.n++;
	fake_measured.c = c;
	fake_measured.used = used;
	fake_measured.level = level;
	fake_gain[c.arfcn & 1023u] = l1_agc_moved(c, used, level);
	return l1_agc_rxlev(l1_agc_power(c, used, level));
}
uint8_t l1_agc_mean(struct gsm_l1_channel c, uint16_t used, int16_t level) { return l1_agc_measured(c, used, level); }
void l1_agc_pace_start(void) {}
