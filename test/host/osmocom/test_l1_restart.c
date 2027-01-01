/* SPDX-License-Identifier: MIT */
/* l1_start() after l1_stop() and after a failed start: the old worker has ended, nothing of its
 * session is left, and the layer is stopped as often as it was started. */
#include <assert.h>
#include <stdatomic.h>
#include <time.h>

/* Layer 1's clock, which the test moves on while the phone waits for the detach. */
static atomic_uint skipped_ms;

static int test_clock(clockid_t id, struct timespec *now) {
	int ret = clock_gettime(id, now);

	now->tv_sec += skipped_ms / 1000u;
	return ret;
}
#define clock_gettime test_clock
#include "../../../src/l1.c"

static atomic_int starts, stops, layer_up;
static int refusal;
static atomic_bool slow; /* the layer takes 300 ms to start */
static atomic_bool hung; /* the DSP */
static atomic_int radio_events;
bool l1hw_dsp_hung(void) { return hung; }
static atomic_int detaching, waits;
static atomic_bool sim_suspended;
/* The network answers the detach after this many of the layer's turns; 0: never. */
static atomic_int answer_after;
static atomic_bool stuck, held; /* the layer doesn't come back from a turn */

int gsm_l1_start(gsm_l1_indication_t cb, void *ctx) {
	(void)ctx;
	assert(cb && !layer_up);
	if (refusal)
		return refusal;
	layer_up = 1;
	starts++;
	if (slow)
		usleep(300 * 1000);
	return 0;
}

void gsm_l1_stop(void) {
	assert(layer_up);
	layer_up = 0;
	stops++;
}

unsigned int gsm_l1_work(unsigned timeout_ms) {
	(void)timeout_ms;
	assert(layer_up);
	while (stuck) {
		held = true;
		usleep(1000);
	}
	if (detaching && sim_suspended) {
		skipped_ms += 1000;
		if (++waits == answer_after)
			detaching = 0;
	}
	usleep(2000);
	return 0;
}

int osmo_l1ctl_inproc_rx(const uint8_t *msg, size_t len) {
	(void)msg;
	(void)len;
	return 0;
}

/* The rest of the layer and the stack, not reached here. */
void cbch_resync(void) {}
void cbch_reset(void) {}
void osmo_l23_sim_resume(void) { sim_suspended = false; }
void osmo_l23_sim_pin_lost(void) {}
bool sim_take_pin_lost(void) { return false; }
void osmo_l23_sim_suspend(void) { sim_suspended = true; }

void cbch_si3(const uint8_t block[23]) {
	(void)block;
}

void gsm_l1_afc_track(struct gsm_l1_afc_track_info *out) {
	memset(out, 0, sizeof(*out));
}

void gsm_l1_pdch_trace(struct gsm_l1_pdch_trace *out) {
	memset(out, 0, sizeof(*out));
}

void gsm_l1_subrange(struct gsm_l1_subrange_info *out) {
	memset(out, 0, sizeof(*out));
}

void gsm_l1_tch_trace(struct gsm_l1_tch_trace *out) {
	memset(out, 0, sizeof(*out));
}

void osmo_l1ctl_inproc_set_bands(uint16_t mask) {
	(void)mask;
}

void osmo_l1ctl_inproc_set_paging_sink(osmo_l1ctl_paging_sink_t sink) {
	(void)sink;
}

void osmo_l1ctl_inproc_set_handover_sink(osmo_l1ctl_handover_sink_t callback) {
	(void)callback;
}

void osmo_l1ctl_inproc_set_probe_sink(osmo_probe_sink_t callback) {
	(void)callback;
}

void siegsm_event_radio(bool on) {
	radio_events += on;
}

bool gsm_l1_can_probe(struct gsm_l1_channel target) {
	(void)target;
	return 0;
}

bool gsm_l1_pm_channel(const struct gsm_l1_channel *c) {
	(void)c;
	return 0;
}

int gsm_l1_request(const struct gsm_l1_msg *req) {
	(void)req;
	return 0;
}

int cbch_block(uint32_t fn, bool good, const uint8_t block[23]) {
	(void)fn;
	(void)good;
	(void)block;
	return 0;
}

bool cbch_si4(const uint8_t block[23], uint16_t arfcn, uint8_t *tsc) {
	(void)block;
	(void)arfcn;
	(void)tsc;
	return false;
}

bool gsm_l1_camped(struct gsm_l1_channel *cell, uint8_t *bsic, uint32_t *fn, int16_t *freq_err) {
	(void)cell;
	(void)bsic;
	(void)fn;
	(void)freq_err;
	return false;
}

int gsm_l1_sim(const uint8_t *apdu, size_t len, uint8_t *resp, size_t max) {
	(void)apdu;
	(void)len;
	(void)resp;
	(void)max;
	return -EIO;
}

const char *gsm_l1_subrange_name(uint8_t status) {
	(void)status;
	return "";
}

uint16_t gsm_l1_band_mask(void) {
	return 0;
}

int osmo_l1ctl_inproc_loss(void) {
	return 0;
}

void osmo_l1ctl_inproc_set_sink(osmo_l1ctl_sink_t sink, void *data) {
	(void)sink;
	(void)data;
}

int osmo_l23_sim_detaching(void) {
	return detaching;
}

void siegsm_event_pin_result(enum siegsm_pin_result result, uint8_t tries) {
	(void)result;
	(void)tries;
}

void toolkit_look(void) {}
void siegsm_event_code_result(enum l23_sim_code code, enum siegsm_pin_result result, uint8_t tries) {
	(void)code;
	(void)result;
	(void)tries;
}

void siegsm_event_puk_result(enum siegsm_pin_result result, uint8_t tries) {
	(void)result;
	(void)tries;
}

int main(void) {
	l1_radio_initial(true);
	refusal = -EIO;
	assert(l1_start() == -EIO);
	assert(!l1_radio_on() && l1_radio_set(true) == -EIO);
	refusal = 0;
	assert(l1_start() == 0);
	assert(l1_radio_on() && starts == 1);
	assert(l1_start() == -EBUSY && starts == 1);

	for (int i = 0; i < 20; i++) {
		pthread_mutex_lock(&radio_lock);
		reset_held = true;
		held_resets = 2;
		pdch.tn = 3;
		pdch.ul = 8;
		pm_parts = 1;
		cbch_active = true;
		pthread_mutex_unlock(&radio_lock);
		pthread_mutex_lock(&si_lock);
		si_have[0] = true;
		pthread_mutex_unlock(&si_lock);
		l1_stop();
		assert(!l1_radio_on() && l1_radio_set(true) == -ENOTCONN);
		assert(l1_start() == 0);
		assert(l1_radio_on() && starts == i + 2 && stops == i + 1);
		assert(!reset_held && !held_resets && pdch.tn == GSM_L1_PDCH_NONE && !pdch.ul);
		assert(!pm_parts && !cbch_active && !si_have[0]);
	}
	/* A detach that gets no answer holds the switch-off up for five seconds. */
	detaching = 1;
	assert(l1_radio(false) == 0 && !l1_radio_on());
	assert(waits == 5);
	detaching = 0;
	assert(l1_radio(true) == 0);
	/* A caller with less time gives it less, and leaves the next one its five seconds. */
	detaching = 1, waits = 0;
	assert(l1_radio_off(2000) == 0 && !l1_radio_on());
	assert(waits == 2);
	detaching = 0;
	assert(l1_radio(true) == 0);
	detaching = 1, waits = 0;
	assert(l1_radio(false) == 0 && waits == 5);
	detaching = 0;
	assert(l1_radio(true) == 0);
	/* The same after a stop without a detach (a DSP restart) and the user's switch. */
	assert(l1_radio_off(0) == 0 && !l1_radio_wanted() && l1_radio_set(true) == 0 && l1_radio_wanted());
	while (!l1_radio_on())
		usleep(1000);
	detaching = 1, waits = 0;
	assert(l1_radio_set(false) == 0);
	while (l1_radio_on())
		usleep(1000);
	assert(waits == 5);
	detaching = 0;
	assert(l1_radio(true) == 0);
	/* An answer ends the wait. */
	detaching = 1, waits = 0, answer_after = 1;
	assert(l1_radio_off(2000) == 0 && waits == 1);
	answer_after = 0;
	assert(l1_radio(true) == 0);
	/* A layer that hangs doesn't hold the caller. */
	struct timespec from, to;
	clock_gettime(CLOCK_MONOTONIC, &from);
	stuck = true;
	while (!held)
		usleep(1000);
	assert(l1_radio_off(500) == -EIO);
	clock_gettime(CLOCK_MONOTONIC, &to);
	long ms = (to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000;
	assert(ms >= 500 && ms < 3500);
	stuck = false;
	while (l1_radio_on())
		usleep(1000);
	assert(l1_radio(true) == 0);
	/* Off for good while the layer starts again: it is off when the call comes back, and stays off. */
	assert(l1_radio(false) == 0);
	for (unsigned i = 0; i < 2; i++) {
		int begun = starts;
		slow = true;
		assert(l1_radio_set(true) == 0);
		while (starts == begun)
			usleep(1000);
		assert(!l1_radio_on());
		assert((i ? l1_radio(false) : l1_radio_off(0)) == 0 && !layer_up);
		usleep(100 * 1000);
		assert(!layer_up && starts == begun + 1);
	}
	slow = false;
	/* A new L1 worker can inherit a suspended SIM from the running stack. */
	assert(sim_suspended);
	l1_stop();
	l1_radio_initial(true);
	assert(l1_start() == 0 && l1_radio_on() && !sim_suspended);
	/* The application hears of a DSP that hangs. */
	int events = radio_events;
	hung = true;
	while (radio_events == events)
		usleep(1000);
	hung = false;
	l1_stop();
	while (layer_up)
		usleep(1000);
	assert(starts == stops);
	return 0;
}
