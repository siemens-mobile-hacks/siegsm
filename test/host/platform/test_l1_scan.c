/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include "l1_internal.h"

struct l1_sched_state l1;
static unsigned int samples, indications, completions;

/* The receiver: per frame the channels of the window published in it, read three frames later. */
static struct {
	uint16_t window[4][L1_SCAN_PER_FRAME];
	unsigned int asked[L1HW_RF_CHANNELS], early[L1HW_RF_CHANNELS];
	uint8_t rxlev[L1HW_RF_CHANNELS];
	int dead, fades;   /* a channel without readings, one whose third reading is lost in a fade */
	bool busy_ring;    /* every other message is refused */
	unsigned int puts, idle;
} radio;

static unsigned armed, started, checked, hit, searches, misses, pending, aborted;
static bool fail_send;

void l1hw_dsp_flags_set(uint16_t flags) {
	assert(L1_SEARCH_PREP_FLAG && flags == L1_SEARCH_PREP_FLAG);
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

void l1_handover_found(void) { assert(0); }
void l1_handover_failed(void) { assert(0); }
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
	if (radio.busy_ring && radio.puts++ % 2 == 0)
		return false;
	for (unsigned int i = 0; i < m->pm_ind.n; i++) {
		assert(m->pm_ind.m[i].c.arfcn == samples);
		radio.rxlev[samples++] = m->pm_ind.m[i].rxlev;
	}
	indications++;
	if (m->flags & GSM_L1_F_LAST)
		completions++;
	return true;
}

struct l1hw_rf_channel l1hw_rf_channel(unsigned int index) {
	return (struct l1hw_rf_channel){.band = L1HW_RF_GSM900, .arfcn = index};
}

uint16_t l1_agc_scanned(struct gsm_l1_channel c, uint16_t used, int16_t level, bool early) {
	assert(used == c.arfcn);
	radio.asked[c.arfcn]++;
	radio.early[c.arfcn] += early;
	return level == L1_LEVEL_NONE ? L1_SCAN_NONE : (uint16_t)level;
}

uint8_t l1_agc_scan_rxlev(uint16_t mean) { return (uint8_t)mean; }

int16_t l1_dsp_mon_level(unsigned int m) {
	assert(m / 4u == (l1.frames & 1u));
	uint16_t at = radio.window[(l1.frames - 3u) & 3u][m % 4u];

	if (at == UINT16_MAX || at == radio.dead)
		return L1_LEVEL_NONE;
	return at == radio.fades ? (radio.asked[at] == 2 ? 10 : 50) : 40;
}

uint16_t l1_slots_neighbour(unsigned int bank, unsigned int k, struct gsm_l1_channel c) {
	(void)bank;
	radio.window[l1.frames & 3u][k] = c.arfcn;
	return c.arfcn;
}

void l1_publish_scan(unsigned int bank) { (void)bank; }
void l1_publish_idle(unsigned int bank) { (void)bank; radio.idle++; }
void l1_dsp_mon_index(unsigned int index) { assert(index == 4u * (l1.frames & 1u)); }

/* The frames a scan of n channels takes. */
static unsigned int scan_frames(unsigned int n) {
	memset(&l1, 0, sizeof(l1));
	memset(radio.window, 0xFF, sizeof(radio.window));
	memset(radio.asked, 0, sizeof(radio.asked));
	memset(radio.early, 0, sizeof(radio.early));
	radio.idle = 0;
	l1.scan_ind.type = GSM_L1_PM_IND;
	l1.scan_to = n;
	l1_sched_scan_start();
	samples = indications = completions = 0;
	while (l1_sched_scan_frame(0)) {
		l1.frames++;
		assert(l1.frames < 2000);
	}
	l1_flush_scan();
	l1_flush_scan();
	assert(samples == n && completions == 1);
	assert(indications == (n + GSM_L1_PM_MAX - 1) / GSM_L1_PM_MAX);
	return l1.frames - radio.idle;
}

static void check_scan(unsigned int n) {
	l1_sched_scan_reset();
	radio.dead = radio.fades = -1;
	/* The first scan: five readings of every channel, two of them while the gain moves. */
	unsigned int frames = scan_frames(n);

	assert(frames >= (5 * n + 3) / 4 && frames <= (5 * n + 3) / 4 + 24);
	for (unsigned int i = 0; i < n; i++)
		assert(radio.asked[i] == 5 && radio.early[i] == 2 && radio.rxlev[i] == 40);
	/* Later ones: two. */
	frames = scan_frames(n);
	assert(frames <= (2 * n + 3) / 4 + 24);
	for (unsigned int i = 0; i < n; i++)
		assert(radio.asked[i] >= 2 && radio.asked[i] <= 4 && radio.rxlev[i] == 40);
}

/* One reading in a fade is a fifth of the mean; a channel without readings has no level, and is
 * asked for at most ten times more in a later scan. */
static void check_readings(void) {
	l1_sched_scan_reset();
	radio.fades = 3;
	radio.dead = 5;
	(void)scan_frames(124);
	assert(radio.rxlev[3] == (4 * 50 + 10) / 5 && radio.rxlev[5] == 0 && radio.rxlev[4] == 40);
	(void)scan_frames(124);
	assert(radio.asked[5] == 11 && radio.rxlev[5] == 0 && radio.asked[4] == 2);
	/* The radio off and on: from the start again. */
	l1_sched_scan_reset();
	(void)scan_frames(124);
	assert(radio.asked[4] == 5);
	/* The thread is late: nothing is lost. */
	radio.busy_ring = true;
	(void)scan_frames(124);
	radio.busy_ring = false;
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
	check_scan(1);
	check_scan(GSM_L1_PM_MAX);
	check_scan(GSM_L1_PM_MAX + 1);
	check_scan(2 * GSM_L1_PM_MAX);
	check_scan(374);
	check_readings();
	return 0;
}
