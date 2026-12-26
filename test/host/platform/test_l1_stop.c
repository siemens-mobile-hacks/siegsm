/* SPDX-License-Identifier: MIT */
/* The end of layer 1's session: the DSP hears BB_OFF once the channel has ended, and the frames go on
 * until it has carried that out. */
#include <assert.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include <siegsm/port/os.h>

#include "l1_internal.h"

struct l1_sched_state l1;
static struct {
	uint64_t us;
	unsigned int frames, ends_after; /* 0: never */
	uint32_t ended_at;
	bool stuck; /* no frame interrupt */
	bool reset, stopped, slept;
} fake;

uint64_t siegsm_time_us(void) { return fake.us; }
void siegsm_sem_init(siegsm_sem_t *s, unsigned int n) { (void)s; (void)n; }
void siegsm_sem_destroy(siegsm_sem_t *s) { (void)s; }

/* What the frame interrupt does meanwhile. */
bool siegsm_sem_timedwait(siegsm_sem_t *s, uint32_t ms) {
	(void)s;
	fake.us += ms * 1000u;
	if (!fake.stuck)
		l1.frames++;
	if (!fake.reset)
		return false;
	fake.frames++;
	if (fake.frames == fake.ends_after) {
		l1.mode = L1_MODE_IDLE;
		l1.reset_wait = 2; /* its BB_OFF waits for the next frame */
		fake.ended_at = l1.frames;
	} else if (l1.mode == L1_MODE_IDLE) {
		l1.reset_wait = 0;
	}
	return false;
}

bool l1_ring_put(struct l1_ring *r, const struct gsm_l1_msg *m) {
	assert(r == &l1.req && m->type == GSM_L1_RESET_REQ && !fake.stopped);
	fake.reset = true;
	l1.reset_wait = 1;
	return true;
}

int l1hw_dsp_init(void) { return 0; }
void l1hw_clock_ms_pll(bool on) { (void)on; }
int l1_dsp_setup(void) { return 0; }
int l1_sched_start(void) { return 0; }
void l1_tch_xram_release(void) {}
void l1_pdch_staging_release(void) {}
void l1_dsp_release(void) {}

void l1_sched_stop(void) {
	assert(!fake.ends_after || (l1.mode != L1_MODE_CAMP && !l1.reset_wait));
	assert(fake.stuck || l1.frames - fake.ended_at >= 5);
	fake.stopped = true;
}

void l1_dsp_sleep(void) {
	assert(fake.stopped);
	fake.slept = true;
}

static void on_ind(void *ctx, const struct gsm_l1_msg *m) {
	(void)m;
	(void)ctx;
}

static void stop(enum l1_mode mode, unsigned int ends_after, bool stuck) {
	memset(&fake, 0, sizeof(fake));
	fake.stuck = stuck;
	assert(gsm_l1_start(on_ind, NULL) == 0);
	l1.mode = mode;
	fake.ends_after = ends_after;
	gsm_l1_stop();
	assert(fake.slept);
}

int main(void) {
	stop(L1_MODE_CAMP, 12, false);
	assert(fake.reset && fake.frames >= 13);
	/* No channel to end. */
	stop(L1_MODE_IDLE, 0, false);
	assert(!fake.reset && fake.us <= 25000u);
	stop(L1_MODE_SCAN, 0, false);
	assert(!fake.reset && fake.us <= 25000u);
	/* Frames that no longer run don't hold the stop up. */
	stop(L1_MODE_CAMP, 0, true);
	assert(fake.us >= 200000u && fake.us <= 330000u);
	return 0;
}
