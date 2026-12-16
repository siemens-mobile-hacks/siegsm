/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <string.h>
#include <hal/rf.h>
#include "l1_internal.h"

struct l1_sched_state l1;
static unsigned int samples, indications, completions, updates;
static bool missing, calibrated;

bool l1_ring_put(struct l1_ring *ring, const struct gsm_l1_msg *m) {
	assert(ring == &l1.ind && !completions);
	assert(m->type == GSM_L1_PM_IND && m->pm_ind.n && m->pm_ind.n <= GSM_L1_PM_MAX);
	for (unsigned int i = 0; i < m->pm_ind.n; i++) {
		assert(m->pm_ind.m[i].c.arfcn == samples++);
		assert(m->pm_ind.m[i].rxlev == (missing ? 0 : 37));
	}
	indications++;
	if (m->flags & GSM_L1_F_LAST)
		completions++;
	return true;
}

struct hal_rf_channel hal_rf_channel(unsigned int index) {
	return (struct hal_rf_channel){.band = HAL_RF_GSM900, .arfcn = index};
}

bool l1_agc_on(void) { return calibrated; }

uint8_t l1_agc_measured(struct gsm_l1_channel c, uint16_t used, int16_t level) {
	(void)c;
	assert(used == 1 && level == 100);
	updates++;
	return 37;
}

int16_t l1_dsp_mon_level(unsigned int m) {
	(void)m;
	return missing ? L1_LEVEL_NONE : 100;
}

uint16_t l1_slots_neighbour(unsigned int bank, unsigned int k, struct gsm_l1_channel c) {
	(void)bank;
	(void)k;
	(void)c;
	return 1;
}

void l1_publish_scan(unsigned int bank) { (void)bank; }
void l1_dsp_mon_index(unsigned int index) { (void)index; }

static void scan(unsigned int n) {
	memset(&l1, 0, sizeof(l1));
	for (unsigned int i = 0; i < 3; i++)
		memset(l1.hist[i].scan_req, 0xff, sizeof(l1.hist[i].scan_req));
	l1.scan_ind.type = GSM_L1_PM_IND;
	l1.scan_to = n;
	samples = indications = completions = updates = 0;
	while (l1_sched_scan_frame(0)) {
		l1.frames++;
		assert(l1.frames < 200);
	}
	l1_flush_scan();
	l1_flush_scan();
	assert(samples == n && completions == 1);
	assert(indications == (n + GSM_L1_PM_MAX - 1) / GSM_L1_PM_MAX);
	assert(updates == (missing ? 0 : n * (calibrated ? 4 : 1)));
}

int main(void) {
	for (unsigned int mode = 0; mode < 4; mode++) {
		missing = mode & 1;
		calibrated = mode & 2;
		scan(1);
		scan(GSM_L1_PM_MAX);
		scan(GSM_L1_PM_MAX + 1);
		scan(2 * GSM_L1_PM_MAX);
	}
	return 0;
}
