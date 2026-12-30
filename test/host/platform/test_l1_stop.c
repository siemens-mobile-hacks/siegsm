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
	unsigned int accept_after, ends_after; /* ends_after == 0: never */
	uint32_t started_at, acked_at;
	unsigned int applied;
	bool stuck; /* no frame interrupt */
	bool irq_disabled, stopped, slept;
} fake;

uint64_t siegsm_time_us(void) { return fake.us; }
void siegsm_sem_init(siegsm_sem_t *s, unsigned int n) { (void)s; (void)n; }
void siegsm_sem_destroy(siegsm_sem_t *s) { (void)s; }
siegsm_irqstate_t siegsm_irq_save(void) {
	assert(!fake.irq_disabled);
	fake.irq_disabled = true;
	return 0;
}
void siegsm_irq_restore(siegsm_irqstate_t state) {
	assert(!state && fake.irq_disabled);
	fake.irq_disabled = false;
}

/* What the frame interrupt does meanwhile. */
bool siegsm_sem_timedwait(siegsm_sem_t *s, uint32_t ms) {
	(void)s;
	assert(!fake.irq_disabled);
	fake.us += ms * 1000u;
	if (fake.stuck)
		return false;
	l1.frames++;
	while (l1.frames >= fake.accept_after && !l1.reset_wait && l1.req.tail != l1.req.head) {
		const struct gsm_l1_msg *req = &l1.req.slot[l1.req.tail];
		l1.req.tail = (l1.req.tail + 1) % l1.req.size;
		if (req->type == GSM_L1_RESET_REQ) {
			l1.reset_wait = 1;
			fake.started_at = l1.frames;
		} else {
			fake.applied++;
		}
	}
	if (l1.reset_wait == 2) {
		l1.reset_wait = 0;
		fake.acked_at = l1.frames;
	} else if (l1.reset_wait && fake.ends_after && l1.frames - fake.started_at == fake.ends_after) {
		l1.mode = L1_MODE_IDLE;
		l1.reset_wait = 2; /* its BB_OFF waits for the next frame */
	}
	return false;
}

bool l1_ring_put(struct l1_ring *r, const struct gsm_l1_msg *m) {
	assert(r == &l1.req && !fake.stopped);
	unsigned int next = (r->head + 1) % r->size;
	if (next == r->tail)
		return false;
	r->slot[r->head] = *m;
	r->head = next;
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
	assert(!fake.irq_disabled);
	assert(!fake.ends_after || (fake.acked_at && l1.mode != L1_MODE_CAMP && !l1.reset_wait));
	assert(fake.stuck || l1.frames - fake.acked_at >= 5);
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

static void stop(enum l1_mode mode, unsigned int ends_after, bool stuck, bool full) {
	memset(&fake, 0, sizeof(fake));
	fake.stuck = stuck;
	assert(gsm_l1_start(on_ind, NULL) == 0);
	l1.mode = mode;
	fake.ends_after = ends_after;
	if (full) {
		const struct gsm_l1_msg request = {.type = GSM_L1_PM_REQ};
		l1.req.head = l1.req.tail = 2;
		for (unsigned int i = 1; i < l1.req.size; i++)
			assert(l1_ring_put(&l1.req, &request));
		assert(!l1_ring_put(&l1.req, &request));
		fake.accept_after = 3;
	}
	gsm_l1_stop();
	assert(fake.slept);
}

int main(void) {
	stop(L1_MODE_CAMP, 12, false, false);
	assert(fake.started_at && fake.acked_at == fake.started_at + 13);
	/* A full ring of pending users' requests must leave room for the shutdown reset. */
	stop(L1_MODE_CAMP, 12, false, true);
	assert(fake.started_at == 3 && fake.acked_at == 16 && !fake.applied);
	/* No channel to end. */
	stop(L1_MODE_IDLE, 0, false, false);
	assert(!fake.started_at && fake.us <= 25000u);
	stop(L1_MODE_SCAN, 0, false, false);
	assert(!fake.started_at && fake.us <= 25000u);
	/* Frames that no longer run don't hold the stop up. */
	stop(L1_MODE_CAMP, 0, true, true);
	assert(!fake.started_at);
	assert(fake.us >= 200000u && fake.us <= 330000u);
	return 0;
}
