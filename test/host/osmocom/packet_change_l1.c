/* SPDX-License-Identifier: MIT */
/*
 * Layer 1's packet channel with a network on the air, for test_packet_change.c. l1_pdch.c is the real
 * one. The fake DSP decodes a block only if the receiver was on its timeslot and carrier in all four
 * frames, and sends a data block only if the USF it was started with came in the block before.
 */
#include <assert.h>
#include <errno.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include "l1_internal.h"
#include "fake_agc.h"
#include "fake_neighbour.h"
#include "packet_change.h"

#define FRAMES 64u /* what is remembered of the receiver */

struct l1_sched_state l1;
struct air_block air_sent[256];
unsigned air_sent_n, air_missed;

static const struct air_channel *channels[2];
static struct {
	uint32_t fn;
	const struct air_channel *channel;
	uint8_t block[23];
	bool taken;
} sky[1024];
static unsigned sky_n;
static struct {
	uint32_t fn;
	uint8_t tn;
	uint16_t arfcn;
} heard[FRAMES];
static struct gsm_l1_msg inds[32];
static unsigned inds_n;
static uint8_t record[23], record_len; /* the uplink block for the next block start */
static unsigned dsp_usf, dsp_tsc;

static uint16_t carrier(const struct air_channel *c, uint32_t fn) { return c->arfcn[(fn + c->maio) % c->n]; }

void air_channels(const struct air_channel *first, const struct air_channel *second) {
	channels[0] = first;
	channels[1] = second;
}

void air_send(const struct air_channel *channel, uint32_t fn, const uint8_t block[23]) {
	assert(sky_n < sizeof(sky) / sizeof(sky[0]) && l1_pdch_block_start(fn));
	sky[sky_n].fn = fn;
	sky[sky_n].channel = channel;
	memcpy(sky[sky_n++].block, block, 23);
}

void air_start(uint32_t fn) {
	l1.fn = fn;
	l1.dsp_ready = true;
	l1.cell = (struct gsm_l1_channel){.arfcn = 30};
	l1_pdch_reset();
}

uint32_t air_frame(void) {
	l1_pdch_frame_start();
	if (l1_pdch_moved())
		l1_pdch_window(l1.frames & 1u);
	l1.fn++;
	l1.frames++;
	return l1.fn;
}

bool air_indication(struct gsm_l1_msg *m) {
	if (!inds_n)
		return false;
	*m = inds[0];
	memmove(inds, inds + 1, --inds_n * sizeof(inds[0]));
	return true;
}

bool l1_ring_put(struct l1_ring *ring, const struct gsm_l1_msg *m) {
	assert(ring == &l1.ind && inds_n < sizeof(inds) / sizeof(inds[0]));
	inds[inds_n++] = *m;
	return true;
}

/* ---- the air ---- */

static bool received(const struct air_channel *c, uint32_t fn) {
	for (uint32_t f = fn; f < fn + 4; f++)
		if (heard[f % FRAMES].fn != f || heard[f % FRAMES].tn != c->tn ||
		    heard[f % FRAMES].arfcn != carrier(c, f) || dsp_tsc != c->tsc)
			return false;
	return true;
}

void l1_slots_receive(unsigned int bank, struct gsm_l1_channel c, uint16_t state) {
	uint32_t next = l1.fn + 1;

	(void)bank;
	(void)state;
	heard[next % FRAMES].fn = next;
	heard[next % FRAMES].tn = l1.pdch_tn;
	heard[next % FRAMES].arfcn = c.arfcn;
}

/* A burst of the phone: on one of the two channels, and all of a block on the same one. */
void l1_slots_transmit(unsigned int bank, struct gsm_l1_channel c) {
	uint32_t next = l1.fn + 1;
	struct air_block *b = &air_sent[air_sent_n];
	const struct air_channel *channel = NULL;

	(void)bank;
	for (unsigned i = 0; i < 2; i++)
		if (channels[i]->tn == l1.pdch_tn && carrier(channels[i], next) == c.arfcn)
			channel = channel && l1_pdch_block_start(next) == false ? (b - 1)->channel : channels[i];
	assert(channel);
	if (!l1_pdch_block_start(next)) {
		assert(air_sent_n && next - (b - 1)->fn < 4 && carrier((b - 1)->channel, next) == c.arfcn);
		return;
	}
	assert(air_sent_n + 1 < sizeof(air_sent) / sizeof(air_sent[0]) && record_len);
	*b = (struct air_block){.fn = next, .channel = channel, .len = record_len};
	memcpy(b->block, record, record_len);
	air_sent_n++;
}

/* ---- the DSP ---- */

int l1_dsp_pdch(unsigned int tsc, unsigned int usf, uint32_t fn) {
	assert(l1_pdch_block_start(fn));
	dsp_usf = usf;
	dsp_tsc = tsc;
	return 0;
}

bool l1_dsp_pdch_dl(uint8_t block[GSM_L1_PDCH_MAX], uint8_t *len, bool *good, bool *data, uint16_t *errors) {
	uint32_t fn = l1.fn - 4;

	*len = 23;
	*errors = 0;
	*good = *data = false;
	if (!l1_pdch_block_start(fn))
		return false;
	for (unsigned i = 0; i < sky_n; i++) {
		if (sky[i].fn != fn || sky[i].taken || !received(sky[i].channel, fn))
			continue;
		sky[i].taken = *good = *data = true;
		memcpy(block, sky[i].block, 23);
		return true;
	}
	air_missed++;
	return true;
}

/* Read two frames before the uplink block, so without the last burst of the one that grants it. */
bool l1_dsp_pdch_ul_selected(void) {
	uint32_t block = l1.fn + 2 - 1;

	while (!l1_pdch_block_start(block))
		block--;
	for (unsigned i = 0; i < sky_n; i++)
		if (sky[i].fn == block && heard[block % FRAMES].fn == block &&
		    heard[block % FRAMES].tn == sky[i].channel->tn &&
		    heard[block % FRAMES].arfcn == carrier(sky[i].channel, block))
			return (sky[i].block[0] & 7u) == dsp_usf;
	return false;
}

void l1_dsp_pdch_ul(const uint8_t *block, uint8_t len, bool control) {
	(void)control;
	record_len = block ? len : 0;
	if (block)
		memcpy(record, block, len);
}

int l1_dsp_send(uint16_t id, const uint16_t *params, size_t n) {
	assert(id == L1_CMD_BB_OFF && !params && !n);
	return 0;
}

bool l1_dsp_pending(void) { return false; }
int l1_dsp_reply(void) { return 0; }
unsigned int l1_dsp_mon_next(void) { return 0; }
void l1_dsp_mon_index(unsigned int index) { (void)index; }
int16_t l1_dsp_camp_level(unsigned int region) { (void)region; return L1_LEVEL_NONE; }
bool l1_dsp_ptcch_octet(unsigned int index, uint8_t *octet) { (void)index; (void)octet; return false; }
void l1_dsp_ptcch_burst(uint8_t bsic, bool wide) { (void)bsic; (void)wide; }
void l1_dsp_ptcch_clear(void) {}

/* ---- the rest of layer 1 ---- */

void l1_tx_pdch_param(uint8_t pcl, uint8_t ta) {
	(void)pcl;
	if (ta == GSM_L1_PDCH_TA_KEEP)
		return;
	l1.pdch_ta = ta;
	l1.pdch_ta_valid = ta != GSM_L1_PDCH_TA_NONE;
}
void l1_tx_pdch_power(const struct gsm_l1_pdch_power *orders) { (void)orders; }
uint8_t l1_tx_pdch_pcl(uint8_t band, uint8_t tn) { (void)band; (void)tn; return 5; }
uint8_t l1_tx_pdch_c(void) { return 0xFF; }
uint8_t l1_tx_pdch_n_avg_i(void) { return 0; }
void l1_tx_pdch_block_level(const struct l1_burst *b) { (void)b; }
bool l1_tx_window(struct gsm_l1_channel c, uint8_t pcl) { (void)c; (void)pcl; return true; }
uint8_t l1_rxlev_of(int16_t level) { return (uint8_t)level; }
void l1_read_monitors(const struct l1_mon_hist *h) { (void)h; }
bool l1_cipher_poll(void) { return false; }
void l1_sync_burst(enum l1_sync_use use) { (void)use; }
void l1_packet_slots(unsigned int bank) { (void)bank; }
void l1_packet_monitor_start(void) {}
void l1_cancel_rach(void) {}
void l1_slots_monitor_at(unsigned int bank, struct gsm_l1_channel c, uint16_t state) { (void)bank; (void)c; (void)state; }
struct l1_win *l1_win_begin(void) { return NULL; }
void l1_win_frame(struct l1_win *w) { (void)w; }
void l1_win_rx(struct l1_win *w) { (void)w; }
void l1_win_tx(struct l1_win *w, bool high, unsigned int ta, bool normal) { (void)w; (void)high; (void)ta; (void)normal; }
void l1_win_monitor(struct l1_win *w) { (void)w; }
void l1_win_interference(struct l1_win *w) { (void)w; }
void l1_win_close(struct l1_win *w) { (void)w; }
void l1_publish(unsigned int bank, const struct l1_win *w) { (void)bank; (void)w; }
void l1hw_dsp_staging_claim(void) {}
void l1hw_dsp_staging_release(void) {}
bool l1hw_dsp_staging_busy(void) { return false; }
void l1hw_dsp_flags_clear(uint16_t flags) { (void)flags; }
uint16_t l1hw_dsp_shared_get(unsigned int word) { (void)word; return 0; }
void l1hw_dsp_shared_set(unsigned int word, uint16_t value) { (void)word; (void)value; }
void l1hw_tpu_frame_ticks(uint32_t n) { (void)n; }
