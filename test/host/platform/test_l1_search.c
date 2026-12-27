/* SPDX-License-Identifier: MIT */
/*
 * The FCCH and SCH search's frame steps (l1_sync.c) against a cell on the air and a DSP that finds
 * its bursts: what FC_INIT gets, how long a try and the search last, which frequency the AFC gets
 * (doc/hw/gsm-l1.md fact 33), and that the SCH window is where the SCH is, whatever the cell's phase.
 */
#include <assert.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include "l1_internal.h"

struct l1_sched_state l1;

static struct {
	bool on;
	int quality, freq;
	uint32_t false_at; /* a burst of noise in this frame */
	uint32_t phase;    /* the burst's tick in our first frame */
	unsigned fades;    /* so many SCH are lost */
} cell;

#define BURST   1184u
#define DECODES 1800u /* the FCCH's result after its burst: about what l1_sync.c saw */
#define PUBLISH 100u  /* ticks into the frame until the next one's window is written */
#define SCH_LEAD 48u  /* the SCH window's frame starts so long before the burst */

static struct {
	uint32_t now;    /* ticks at this frame's start */
	uint32_t length; /* and its length */
	uint32_t from;   /* the detection window's start */
	uint32_t sch_from; /* the start of the SCH window's frame */
	uint32_t shortest; /* frame */
	bool running, sch;
	uint16_t threshold[32];
	unsigned tries;
	uint32_t tried[32]; /* the frame of each FC_INIT */
	int16_t afc[8];
	unsigned afcs;
	int result;
} sim;

void l1hw_tpu_frame_ticks(uint32_t n) {
	sim.length = n;
	if (n < sim.shortest)
		sim.shortest = n;
}
uint16_t l1hw_tpu_counter(void) { return 50; }
void l1hw_afc_set(uint16_t v, bool on) { (void)v; (void)on; }
uint16_t l1hw_dsp_shared_get(unsigned int word) { (void)word; return 0x256; }
bool l1_dsp_pending(void) { return false; }
int l1_dsp_reply(void) { return 0; }
void l1_dsp_fcch_arm(void) { sim.running = false; }
void l1_dsp_sch_arm(void) { sim.sch = true; }
bool l1_dsp_sch_busy(void) { return false; }
void l1_dsp_rearm_modulator(unsigned int band) { (void)band; }
void l1_slots_rf_init(unsigned int bank) { (void)bank; }
uint16_t l1_slots_receive_sync(unsigned int bank, struct gsm_l1_channel c) { (void)bank; (void)c; return 0; }
void l1_publish_quiet(unsigned int bank) { (void)bank; }
void l1_publish_idle(unsigned int bank) { (void)bank; }
void l1_publish_sch(unsigned int bank) {
	(void)bank;
	/* Not written in time, it runs a frame later. */
	sim.sch_from = sim.now + sim.length + (sim.length < PUBLISH ? 10000u : 0);
}
void l1_publish_rf_init(unsigned int bank, bool first) { (void)bank; (void)first; }
void l1_camp(void) { l1.mode = L1_MODE_CAMP; }
void l1_afc_camp_start(uint8_t band, uint8_t n) { (void)band; (void)n; }

uint16_t l1_afc_sync(int16_t freq) {
	sim.afc[sim.afcs++] = freq;
	cell.freq -= freq * 7 / 10;
	return 0x8000u;
}

int l1_dsp_send(uint16_t id, const uint16_t *params, size_t n) {
	if (id == L1_CMD_BB_OFF)
		return 0;
	assert(id == L1_CMD_FC_INIT && n == 3 && params[0] == 0 && params[2] == 0x23);
	sim.tried[sim.tries] = l1.frames;
	sim.threshold[sim.tries++] = params[1];
	return 0;
}

void l1_publish_fcch(unsigned int bank, enum l1_fcch_step step) {
	(void)bank;
	if (step == L1_FCCH_START) {
		sim.running = true;
		sim.from = sim.now + sim.length;
	}
}

static bool burst_starts(uint32_t t, uint32_t tdma) {
	return t >= cell.phase && (t - cell.phase) % 10000u == 0 && (t - cell.phase) / 10000u % 51u % 10u == tdma &&
	       (t - cell.phase) / 10000u % 51u < 50u;
}

/* The first burst wholly in the window whose result is out before this frame. */
bool l1_dsp_fcch_done(uint16_t out[5]) {
	if (!sim.running)
		return false;
	for (uint32_t t = sim.from; t + BURST + DECODES <= sim.now; t++) {
		uint32_t frame = t / 10000u;
		bool noise = cell.false_at && frame == cell.false_at && t % 10000u == 5000u;

		if (!noise && !(cell.on && burst_starts(t, 0) && cell.quality >= sim.threshold[sim.tries - 1u]))
			continue;
		out[0] = 2;
		out[1] = (uint16_t)((t - sim.from) / 8u);
		out[2] = noise ? 0x74 : (uint16_t)cell.quality;
		out[4] = (uint16_t)(noise ? 3000 : cell.freq);
		return true;
	}
	return false;
}

bool l1_dsp_sch_done(uint16_t out[4], int16_t *position) {
	bool hit = false;

	for (uint32_t t = sim.sch_from; t < sim.sch_from + 2u * SCH_LEAD; t++)
		hit |= burst_starts(t, 1);
	if (l1.sch_reads == 2u && hit && cell.fades) {
		cell.fades--;
		hit = false;
		sim.sch_from = 0;
	}
	*position = 0x256;
	out[1] = !hit || cell.freq > 500 || cell.freq < -500;
	out[2] = out[3] = 0;
	return l1.sch_reads >= 2;
}

void l1_handover_found(void) { assert(0); }
void l1_handover_failed(void) { assert(0); }
bool l1_ring_put(struct l1_ring *ring, const struct gsm_l1_msg *m) {
	assert(ring == &l1.ind && m->type == GSM_L1_FBSB_CONF && sim.result < 0);
	sim.result = m->fbsb_conf.result;
	return true;
}

static unsigned search(void) {
	memset(&sim, 0, sizeof(sim));
	memset(&l1, 0, sizeof(l1));
	sim.result = -1;
	sim.shortest = 10000;
	sim.length = 10000;
	l1.mode = L1_MODE_FBSB;
	l1.fbsb = L1_FBSB_RF_QUIET;
	l1.fbsb_timeout_frames = L1_FBSB_FRAMES;
	l1_fcch_start(&l1.fc_search);
	while (l1.mode == L1_MODE_FBSB) {
		l1.frames++;
		sim.now += sim.length;
		sim.length = 10000;
		l1_sched_fbsb_frame(0);
		assert(l1.frames < L1_FBSB_FRAMES);
	}
	assert(sim.result >= 0);
	return l1.frames;
}

/* The EL71's frames with the cell at different phases: a correction below 2500 is a frame longer, and
 * after a bad SCH the next FCCH comes in the middle of a frame. So the second try finds the cell. */
static void check_phases(void) {
	cell.on = true;
	cell.quality = 0x90;
	cell.freq = 100;
	for (cell.phase = 0; cell.phase < 10000u; cell.phase += 16u) {
		for (unsigned fades = 0; fades < 3; fades++) {
			cell.fades = fades;
			(void)search();
			assert(sim.result == GSM_L1_FBSB_OK && sim.tries <= 2u + fades);
			assert(cell.fades == 0 && sim.shortest >= 2500u);
		}
	}
}

int main(void) {
	check_phases();
	memset(&cell, 0, sizeof(cell));
	cell.phase = 4400; /* the first burst's SCH can be had */

	/* No cell: four tries of twelve windows, the threshold down to its least. */
	assert(search() <= 64 && sim.result == GSM_L1_FBSB_NOT_FOUND && sim.tries == 4 && !sim.afcs);
	assert(sim.threshold[0] == 0x73 && sim.threshold[1] == 0x6F && sim.threshold[3] == 0x6F);
	for (unsigned i = 1; i < 4; i++)
		assert(sim.tried[i] - sim.tried[i - 1] == L1_FCCH_WINDOWS + 1u);

	/* A good one: the first burst. */
	cell.on = true;
	cell.quality = 0x90;
	cell.freq = 100;
	(void)search();
	assert(sim.result == GSM_L1_FBSB_OK && sim.tries == 1 && sim.afcs == 1 && sim.afc[0] == 100);

	/* A weak one, under the first threshold. */
	cell.quality = 0x70;
	cell.freq = 100;
	(void)search();
	assert(sim.result == GSM_L1_FBSB_OK && sim.tries == 2);

	/* Far off, as an E71's: two bursts, then the AFC, six frames, and once more. */
	cell.quality = 0x90;
	cell.freq = -990;
	assert(search() < 70); 
	assert(sim.result == GSM_L1_FBSB_OK && sim.tries == 3 && sim.afcs == 2 && sim.afc[0] == -990);
	assert(sim.threshold[1] == 0x7D && sim.afc[1] == -297);

	/* Off by more than the SCH's limit, which still decodes: at once. */
	cell.freq = 410;
	(void)search();
	assert(sim.result == GSM_L1_FBSB_OK && sim.tries == 2 && sim.afc[0] == 410 && sim.afc[1] == 123);

	/* A false burst in the first try: its frequency goes nowhere. */
	cell.freq = 100;
	cell.false_at = 7;
	(void)search();
	assert(sim.result == GSM_L1_FBSB_OK && sim.tries == 2 && sim.afcs == 1 && sim.afc[0] == 100);
	return 0;
}
