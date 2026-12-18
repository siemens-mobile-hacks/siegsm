/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include "l1_internal.h"

struct l1_sched_state l1;
static unsigned int samples, indications, completions, updates;
static bool missing, calibrated;

static unsigned armed, started, checked, hit, searches, misses, pending, aborted;
static bool fail_send;

void l1hw_dsp_flags_set(uint16_t flags) {
	assert(flags == 0x80);
}

bool l1_dsp_pending(void) {
	if (!pending)
		return false;
	pending--;
	return true;
}

int l1_dsp_reply(void) { return 0; }
void l1_dsp_fcch_arm(void) { armed++; }

bool l1_dsp_fcch_done(uint16_t out[5]) {
	assert(started && ++checked <= 12);
	out[0] = checked == hit ? 2 : 0;
	return true;
}

int l1_dsp_send(uint16_t id, const uint16_t *params, size_t n) {
	assert(armed && id == L1_CMD_FC_INIT && n == 3);
	assert(params[0] == 1 && params[1] == 0x73 && params[2] == 0x21);
	return fail_send ? -1 : 0;
}

void l1_publish_fcch(unsigned int bank, enum l1_fcch_step step) {
	assert(bank == l1.bank);
	if (step == L1_FCCH_START)
		started++;
}

uint16_t l1_slots_receive_sync(unsigned int bank, struct gsm_l1_channel c) {
	assert(bank == l1.bank && c.arfcn == 517);
	return 0;
}

static void probe(unsigned detection, unsigned delay) {
	memset(&l1, 0, sizeof(l1));
	l1.mode = L1_MODE_CAMP;
	l1.have_fn = l1.block_read = l1.cbch_enabled = true;
	l1.cell.arfcn = 512;
	l1.bsic = 42;
	l1.fcch[4] = 31;
	l1.pdch_tn = GSM_L1_PDCH_NONE;
	l1.ccch_mode = GSM_L1_CCCH_COMBINED;
	l1.probe.cell.arfcn = 517;
	l1.probe.phase = PROBE_QUEUED;
	l1.probe.token = 123;
	hit = detection;
	armed = started = checked = searches = misses = pending = aborted = 0;
	for (unsigned mf = 0; mf < 4; mf++) {
		l1.fn = mf * 51u + 20;
		l1.rx_fn = l1.fn - 4;
		assert(!l1_probe_frame()); /* TN0 broadcast at 32 */
	}
	l1.fn = GSM_L1_HYPERFRAME - 31;
	l1.rx_fn = l1.fn - 4;
	l1.ccch_mode = GSM_L1_CCCH_NON_COMBINED;
	assert(!gsm_l1_can_probe(l1.probe.cell));
	l1.ccch_mode = GSM_L1_CCCH_COMBINED;
	l1.grant_wait = 1;
	assert(!gsm_l1_can_probe(l1.probe.cell));
	l1.grant_wait = 0;
	l1.rach_pending = true;
	assert(!gsm_l1_can_probe(l1.probe.cell));
	l1.rach_pending = false;
	l1.dm = true;
	assert(!gsm_l1_can_probe(l1.probe.cell));
	l1.dm = false;
	l1.pdch_tn = 1;
	assert(!gsm_l1_can_probe(l1.probe.cell));
	l1.pdch_tn = GSM_L1_PDCH_NONE;
	l1.rx_bursts = 1;
	assert(!l1_probe_frame());
	l1.rx_bursts = 0;
	pending = 1;
	assert(!l1_probe_frame() && !armed);
	fail_send = true;
	l1.hist[0].scan_req[0] = 123;
	assert(!l1_probe_frame() && armed == 1 && l1.block_read && l1.hist[0].scan_req[0] == 123);
	fail_send = false;
	assert(l1_probe_frame() && armed == 2 && !l1.block_read);
	pending = delay;
	while (l1.probe.phase != PROBE_OFF) {
		l1.fn++;
		assert(l1.fn % 51 < 38);
		(void)l1_probe_frame();
		assert(l1.cell.arfcn == 512 && l1.bsic == 42 && l1.cbch_enabled && l1.fcch[4] == 31);
	}
	if (delay >= 4) {
		assert(!started && !checked && !misses && !searches && aborted == 1);
		return;
	}
	assert(started == 1 && checked == (hit ? hit : 12));
	assert(misses == !hit && searches == !!hit);
}

bool l1_ring_put(struct l1_ring *ring, const struct gsm_l1_msg *m) {
	assert(ring == &l1.ind);
	if (m->type == GSM_L1_FBSB_CONF) {
		assert(m->fbsb_conf.probe_token == 123);
		assert(m->fbsb_conf.cell.arfcn == 517 && m->fbsb_conf.fn == l1.fn);
		if (m->fbsb_conf.probe_carrier < 0)
			aborted++;
		else if (m->fbsb_conf.probe_carrier)
			searches++;
		else
			misses++;
		return true;
	}
	assert(!completions);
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

struct l1hw_rf_channel l1hw_rf_channel(unsigned int index) {
	return (struct l1hw_rf_channel){.band = L1HW_RF_GSM900, .arfcn = index};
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
	probe(0, 0);
	probe(0, 3);
	probe(0, 4);
	l1.probe.phase = PROBE_QUEUED;
	l1.frames = 408;
	assert(!l1_probe_frame() && aborted == 2 && l1.probe.phase == PROBE_OFF);
	l1.frames = 0;
	l1.probe.phase = PROBE_QUEUED;
	l1.rach_pending = true;
	assert(!l1_probe_frame() && aborted == 3 && l1.probe.phase == PROBE_OFF);
	probe(1, 0);
	probe(12, 1);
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
