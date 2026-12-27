/* SPDX-License-Identifier: MIT */
/*
 * The power level and the timing advance the transmit windows get (TS 45.008 10.2.1, TS 45.010
 * 6.5.2 and 6.6) from the orders of a call and of the packet channel, which must not mix; and the
 * length of the frame a CBCH on another timeslot gives back; and the receive gains of the camp. The
 * scheduler, the camp, the packet
 * channel and the power code are the real ones: only the ramp's calibration is a fake.
 */
#include <assert.h>
#include <string.h>

#define l1_txpwr_ramp recorded_ramp
#include "l1_txpower.c"
#include <errno.h>
#include "l1_afc.h"
#include "fake_agc.h"
#include "fake_neighbour.h"

static struct {
	unsigned windows;
	uint8_t band, pcl;
	unsigned ta;
	bool normal;
} sent;

int l1_txpwr_ramp(const struct l1_txpwr_cal *c, uint8_t band, uint8_t pcl,
                  const struct l1_txpwr_cond *cond, struct l1_txpwr_ramp *out) {
	(void)c;
	(void)cond;
	memset(out, 0, sizeof(*out));
	sent.band = band;
	sent.pcl = pcl;
	return 0;
}

void l1_win_tx(struct l1_win *w, bool high_band, unsigned int timing_advance, bool normal) {
	(void)w;
	assert(high_band == l1_high_band(sent.band));
	sent.windows++;
	sent.ta = timing_advance;
	sent.normal = normal;
}

static uint32_t frame_ticks;
void l1hw_tpu_frame_ticks(uint32_t n) { frame_ticks = n; }

/* ---- the DSP: a downlink block when asked for, with a timing error of 40 ticks ---- */

static bool block_there;
static uint16_t level_word = 0xFFD5;
/* The DSP's clock: with dsp_stops it stands while layer 1 rests, and a command starts it. */
static bool dsp_stops, dsp_stopped;
static unsigned dsp_rested; /* frames */
uint16_t l1hw_dsp_shared_get(unsigned int word) {
	assert(!dsp_stopped);
	return word == 0x8Fu ? 30000 : word == 0x8Cu ? 40 : word == 0x8Au ? level_word : 0;
}
bool l1_dsp_dl_block(uint8_t block[GSM_L1_BLOCK_BYTES], unsigned int *status, uint8_t *errors) {
	(void)block;
	*status = 0;
	*errors = 0;
	return block_there;
}

volatile bool l1_tx_allowed = true;
static unsigned sync_uses[L1_SYNC_PACKET + 1];
void l1_afc_tx_level(uint8_t pcl) { (void)pcl; }
bool l1_afc_burst(enum l1_sync_use u, uint16_t f, uint16_t q, uint16_t k) {
	assert(f == 0 && q == (30000u * 0x7777u) >> 16 && k == 0);
	sync_uses[u]++;
	return true;
}
bool l1_afc_word_fresh(uint16_t freq, uint16_t level) { return freq == 0 && level < 0x8000u; }
void l1_afc_search_start(uint8_t band) { (void)band; }
static uint16_t learnt_level;
void l1_afc_serving_level(uint16_t eighths) { learnt_level = eighths; }
uint16_t l1_afc_start(void) { return 0; }
uint16_t l1_afc_word_taken(uint16_t w) { return w; }
static struct { unsigned count; uint8_t algo, key0; } cipher_sent;
void l1_cipher_key(uint8_t algo, const uint8_t key[GSM_L1_KEY_BYTES], uint8_t len) {
	(void)len;
	cipher_sent.count++;
	cipher_sent.algo = algo;
	cipher_sent.key0 = key[0];
}
bool l1_cipher_poll(void) { return false; }
static int16_t monitor_level = L1_LEVEL_NONE;
/* The camp's radio (check_camp_gain): what the windows of the last frames measured, at which gain. */
static struct {
	bool on;
	unsigned power_x8[3]; /* ARFCN 30, 60, 61 */
	struct radio_window {
		bool rx;
		uint16_t rx_gain;
		uint16_t arfcn[3], gain[3];
	} window[4];
} radio;
static struct radio_window *published(void) { return &radio.window[l1.frames & 3u]; }
static int16_t radio_level(uint16_t arfcn, uint16_t gain) {
	return fake_level(radio.power_x8[arfcn == 30 ? 0 : arfcn - 59], gain);
}
/* The packet channel's monitors: the DSP puts each result at its index and counts it on, or at 0
 * while the index is none of the eight. Late, it gets to a frame's results at the next monitor only. */
static struct {
	bool on, late, lost;
	unsigned index;
	uint16_t word[8]; /* bit 15: taken */
	unsigned published, waiting; /* the windows' monitors: 1 the serving cell's, 4 the interference's */
	struct gsm_l1_channel c, waiting_c;
	uint16_t gain, waiting_gain;
	uint16_t power_x8[4]; /* the timeslots' */
	unsigned frames[26];  /* interference windows by frame number */
} mon;
/* The BCCH carriers: the serving cell's, 30, at -60 dBm, the others 1 dB weaker each from 60 on. */
static unsigned mon_carrier(struct gsm_l1_channel c) {
	return c.arfcn == 30 ? 480 : 480 + 8 * (c.arfcn - 59u);
}
static void mon_results(unsigned n, struct gsm_l1_channel c, uint16_t gain) {
	for (unsigned k = 0; k < n; k++) {
		bool given = mon.index < 8;

		mon.word[given ? mon.index : 0] = (uint16_t)fake_level(n == 1 ? mon_carrier(c) : mon.power_x8[k], gain);
		mon.index = !given ? 0xFFFF : (mon.index + 1) % 8;
	}
}
static void mon_frame(void) {
	if (!mon.published)
		return;
	mon_results(mon.waiting, mon.waiting_c, mon.waiting_gain);
	mon.waiting = mon.lost ? 0 : mon.published;
	mon.waiting_c = mon.c;
	mon.waiting_gain = mon.gain;
	if (!mon.late) {
		mon_results(mon.waiting, mon.waiting_c, mon.waiting_gain);
		mon.waiting = 0;
	}
	mon.published = 0;
}
unsigned int l1_dsp_mon_next(void) { return mon.index; }
int16_t l1_dsp_camp_level(unsigned int region) {
	if (mon.on) {
		uint16_t raw = mon.word[region];

		mon.word[region] |= 0x8000u;
		return raw & 0x8000u ? L1_LEVEL_NONE : (int16_t)raw;
	}
	if (!radio.on)
		return region ? L1_LEVEL_NONE : monitor_level;
	struct radio_window *w = &radio.window[(l1.frames - 3u) & 3u];
	unsigned k = region & 3u;
	uint16_t arfcn = w->arfcn[k];

	w->arfcn[k] = 0; /* marked taken */
	return arfcn ? radio_level(arfcn, w->gain[k]) : L1_LEVEL_NONE;
}
int l1_dsp_cch_rx(unsigned int tsc, enum l1_blk_class cls, uint32_t fn) {
	(void)tsc;
	(void)cls;
	(void)fn;
	dsp_stopped = false;
	return 0;
}
/* The command pipe: with pipe_one a command fills it until the test empties it. */
static bool pipe_one, pipe_full;
static int pipe_send(void) {
	if (pipe_one && pipe_full)
		return -EBUSY;
	pipe_full = true;
	return 0;
}
static uint32_t cch_tx_fn;
static unsigned cch_tx;
int l1_dsp_cch_tx(unsigned int tsc, uint32_t fn) {
	(void)tsc;
	int ret = pipe_send();
	if (ret == 0) {
		cch_tx++;
		cch_tx_fn = fn;
	}
	return ret;
}
static bool early_there;
bool l1_dsp_dl_early(unsigned int bursts) { return early_there && bursts == 2; }
void l1_dsp_frame_ack(void) { assert(!dsp_stopped); }
void l1_dsp_mon_index(unsigned int index) { mon.index = index; }
static uint32_t pdch_fn;
static unsigned pdch_tsc, pdch_usf, pdch_commands;
int l1_dsp_pdch(unsigned int tsc, unsigned int usf, uint32_t fn) {
	pdch_tsc = tsc;
	pdch_usf = usf;
	pdch_fn = fn;
	pdch_commands++;
	return 0;
}
static bool packet_there;
bool l1_dsp_pdch_dl(uint8_t b[GSM_L1_PDCH_MAX], uint8_t *len, bool *good, bool *data,
                    uint16_t *errors) {
	memset(b, 0, GSM_L1_PDCH_MAX);
	*len = 23;
	*errors = 0;
	*good = *data = true;
	return packet_there;
}
static uint8_t staged[2], staged_len;
static uint32_t cleared_fn; /* the frame the uplink record was cleared last */
static bool data_expected, data_granted; /* the network gives the phone every block */
void l1_dsp_pdch_ul(const uint8_t *b, uint8_t len, bool control) {
	if (b) {
		assert(control || data_expected);
		memcpy(staged, b, len < 2 ? len : 2);
		staged_len = len;
	} else {
		cleared_fn = l1.fn;
	}
}
bool l1_dsp_pdch_ul_selected(void) { return data_granted; }
bool l1_dsp_pending(void) { return false; }
static struct {
	bool good;
	unsigned bursts, cleared, asked;
	uint8_t octet, bsic;
	bool wide;
} ptcch;
void l1_dsp_ptcch_burst(uint8_t bsic, bool wide) { ptcch.bursts++; ptcch.bsic = bsic; ptcch.wide = wide; }
void l1_dsp_ptcch_clear(void) { ptcch.cleared++; }
bool l1_dsp_ptcch_octet(unsigned int index, uint8_t *octet) {
	ptcch.asked = index;
	*octet = ptcch.octet;
	return ptcch.good;
}
void l1_dsp_rach_words(uint8_t ra, uint8_t bsic) { (void)ra; (void)bsic; assert(!dsp_stopped); }
int l1_dsp_reply(void) { return 0; }
static uint16_t dsp_sent[64];
static bool sound; /* another user of the DSP */
bool l1hw_dsp_idle_ok(void) { return !sound; }
bool l1hw_dsp_rest(bool rest) {
	dsp_stopped = dsp_stops && rest;
	dsp_rested += dsp_stopped;
	return dsp_stopped;
}
static bool dsp_hung;
bool l1hw_dsp_hung(void) { return dsp_hung; }
static unsigned dsp_sends;
int l1_dsp_send(uint16_t id, const uint16_t *p, size_t n) {
	dsp_stopped = false;
	(void)p;
	(void)n;
	dsp_sent[dsp_sends++ % 64u] = id;
	return pipe_send();
}

/* The receiver's supply: a window that uses the receiver needs it on and its init telegrams sent,
 * and those a whole frame of supply first. */
static struct {
	bool switched, fixed, initialised, used, checked;
	uint32_t since;
	unsigned offs, rf_inits, windows, rounds;
} supply;
bool l1hw_rf_board_power(bool on) {
	if (supply.fixed)
		return false;
	assert(on != supply.switched);
	supply.switched = on;
	supply.since = l1.frames;
	supply.offs += !on;
	if (!on)
		supply.initialised = false;
	return true;
}
void l1_dsp_rearm_modulator(unsigned int band) { (void)band; assert(0); }
uint16_t l1_afc_handover_start(uint8_t band) { (void)band; assert(0); }
uint16_t l1_afc_handover_return(void) { assert(0); }
static bool varying;
void l1_afc_slept(uint32_t frames) { (void)frames; }
bool l1_afc_level_varies(void) { return varying; }
static unsigned int modulator_band;
void l1_dsp_modulator_band(unsigned int band) { modulator_band = band; }
bool l1_dsp_setup_poll(void) { return true; }
int l1_dsp_tch26(unsigned int tn, unsigned int tsc, uint32_t fn, uint8_t type, uint8_t sub) { (void)tn; (void)tsc; (void)fn; (void)type; (void)sub; return 0; }
int l1_dsp_tch_dl(uint8_t b[GSM_L1_BLOCK_BYTES], bool facch, uint16_t *errors) { (void)b; (void)facch; (void)errors; return 0; }
void l1_dsp_tch_facch_go(void) {}
void l1_dsp_tch_ul(const uint8_t b[GSM_L1_BLOCK_BYTES], unsigned base) { (void)b; (void)base; }
void l1_dsp_ul_block(const uint8_t b[GSM_L1_BLOCK_BYTES]) { (void)b; }
void l1_flush_scan(void) {}
bool l1_probe_frame(void) { return false; }
void l1_publish(unsigned int bank, const struct l1_win *w) {
	(void)bank;
	(void)w;
	if (supply.checked && supply.used)
		assert(supply.switched && supply.initialised);
	supply.windows += supply.used;
	supply.used = false;
}
static unsigned idles, idle_bank;
void l1_publish_idle(unsigned int bank) { idles++; idle_bank = bank; }
void l1_publish_quiet(unsigned int bank) { (void)bank; }
void l1_publish_rf_init(unsigned int bank, bool first) {
	(void)bank;
	(void)first;
	assert(!supply.checked || (supply.switched && l1.frames - supply.since >= 1));
	supply.initialised = true;
	supply.rf_inits++;
}
void l1_sched_fbsb_frame(unsigned int bank) { (void)bank; }
void l1_sched_scan_start(void) {}
void l1_sched_scan_reset(void) {}
static unsigned scans;
bool l1_sched_scan_frame(unsigned int bank) {
	(void)bank;
	assert(!supply.checked || (supply.switched && supply.initialised));
	scans++;
	return false;
}
static struct gsm_l1_channel monitored;
static uint16_t monitor_gain;
void l1_slots_monitor_at(unsigned int bank, struct gsm_l1_channel c, uint16_t state) { (void)bank; monitored = c; monitor_gain = state; mon.c = c; mon.gain = state; }
uint16_t l1_slots_neighbour(unsigned int bank, unsigned int k, struct gsm_l1_channel c) {
	(void)bank;
	published()->arfcn[k] = c.arfcn;
	return published()->gain[k] = l1_agc_gain(c);
}
uint16_t l1_slots_monitor(unsigned int bank, struct gsm_l1_channel c) { return l1_slots_neighbour(bank, 0, c); }
static uint16_t receive_gain, received_arfcn, transmitted_arfcn;
void l1_slots_receive(unsigned int bank, struct gsm_l1_channel c, uint16_t state) {
	(void)bank;
	received_arfcn = c.arfcn;
	receive_gain = state;
	published()->rx = true;
	published()->rx_gain = state;
}
void l1_slots_transmit(unsigned int bank, struct gsm_l1_channel c) { (void)bank; transmitted_arfcn = c.arfcn; }
struct l1_win *l1_win_begin(void) { return NULL; }
void l1_win_close(struct l1_win *w) { (void)w; }
void l1_win_frame(struct l1_win *w) { (void)w; }
void l1_win_monitor(struct l1_win *w) { (void)w; supply.used = true; mon.published = 1; }
void l1_win_interference(struct l1_win *w) {
	(void)w;
	mon.published = 4;
	mon.frames[(l1.fn + 1u) % 26u]++;
}
void l1_win_neighbour(struct l1_win *w, unsigned int k) { (void)w; (void)k; supply.used = true; }
void l1_win_rx(struct l1_win *w) { (void)w; supply.used = true; }
void l1hw_afc_set(uint16_t value, bool enable) { (void)value; (void)enable; }
bool l1hw_antenna_detect(void) { return false; }
bool l1hw_tx_second_set(void) { return false; }
void l1hw_dsp_flags_clear(uint16_t flags) { (void)flags; }
void l1hw_dsp_shared_fill(unsigned int word, uint16_t value, size_t n) { (void)word; (void)value; (void)n; }
void l1hw_dsp_shared_set(unsigned int word, uint16_t value) { if (word == 0x8Au) level_word = value; }
bool l1hw_dsp_staging_busy(void) { return false; }
void l1hw_dsp_staging_claim(void) {}
void l1hw_dsp_staging_release(void) {}
void l1hw_dsp_xram_claim(void) {}
void l1hw_dsp_xram_release(void) {}
struct l1hw_rf_channel l1hw_rf_channel(unsigned int i) { (void)i; return (struct l1hw_rf_channel){0}; }
unsigned int l1hw_rf_index(uint8_t band, uint16_t arfcn) { (void)band; (void)arfcn; return 0; }
int16_t l1hw_rf_level_ref(void) { return 0; }
void l1hw_tpu_mid_irq_tick(uint32_t tick) { (void)tick; }
void l1hw_tpu_publish(unsigned int bank, const struct l1hw_tpu_event *e, size_t n, uint32_t groups) { (void)bank; (void)e; (void)n; (void)groups; }
void l1hw_tpu_ramp(const uint16_t up[L1HW_TPU_RAMP_STEPS], const uint16_t down[L1HW_TPU_RAMP_STEPS]) { (void)up; (void)down; }
void siegsm_sem_post(siegsm_sem_t *s) { (void)s; }

static void call_order(uint8_t pcl, uint8_t ta) {
	struct gsm_l1_msg m = {.type = GSM_L1_PARAM_REQ, .param = {.timing_advance = ta, .tx_power = pcl}};
	l1_sched_apply(&m);
}

static void packet_order(uint8_t pcl, uint8_t ta) {
	struct gsm_l1_msg m = {.type = GSM_L1_PDCH_PARAM_REQ,
	                       .pdch_param = {.timing_advance = ta, .tx_power = pcl}};
	l1_sched_apply(&m);
}

/* A frame of an uplink block on the packet channel. */
static bool packet_burst(uint8_t pcl, unsigned ta) {
	unsigned before = sent.windows;

	l1.pdch_tx[0].slot.active = true;
	l1.pdch_tx[0].fn = l1.fn + 1;
	l1_pdch_window(0);
	return sent.windows == before + 1 && sent.normal && sent.pcl == pcl && sent.ta == ta;
}

static bool access_burst(uint8_t ra, uint8_t pcl) {
	unsigned before = sent.windows;

	l1.tx_kind = L1_TX_RACH;
	l1.rach_ra = ra;
	l1_sched_camp_frame(0);
	l1.tx_kind = L1_TX_NONE;
	return sent.windows == before + 1 && !sent.normal && sent.pcl == pcl && sent.ta == 0;
}

static struct gsm_l1_msg indications[8];

static void camp(uint8_t band, uint16_t arfcn) {
	level_word = 0;
	l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .fn = 1000,
	                             .cell = {.band = band, .arfcn = arfcn}, .pdch_tn = GSM_L1_PDCH_NONE,
	                             .ind = {.slot = indications, .size = 8}};
}

static void check_orders(void) {
	camp(GSM_L1_BAND_GSM900, 30);
	/* A call near the cell: the lowest power, and an advance of its own. */
	call_order(5, 0);
	l1.dm = true;
	call_order(19, 30);
	for (unsigned i = 0; i < 102 * 20; i++)
		l1_tx_frame(l1.fn++);
	assert(l1.tx_level == 19 && l1.dm_ta == 30);
	struct gsm_l1_msg end = {.type = GSM_L1_DM_REL_REQ};
	l1_sched_apply(&end);

	/* The next packet access: MS_TXPWR_MAX_CCH, no timing advance. */
	packet_order(7, GSM_L1_PDCH_TA_NONE);
	assert(access_burst(0x78, 7));
	/* The circuit-switched access keeps its own level. */
	assert(access_burst(0x10, 19));
	/* An assignment without a timing advance: nothing goes out until one comes. */
	assert(!packet_burst(7, 0) && !packet_burst(7, 30));
	packet_order(GSM_L1_PDCH_POWER_KEEP, 12);
	assert(packet_burst(7, 12));
	packet_order(GSM_L1_PDCH_POWER_KEEP, GSM_L1_PDCH_TA_KEEP);
	assert(packet_burst(7, 12));
	packet_order(GSM_L1_PDCH_POWER_KEEP, 63);
	assert(packet_burst(7, 63));
	packet_order(GSM_L1_PDCH_POWER_KEEP, 0);
	assert(packet_burst(7, 0));
	packet_order(GSM_L1_PDCH_POWER_KEEP, 64);
	assert(packet_burst(7, 63));

	/* Neither side's orders reach the other. */
	call_order(9, 3);
	assert(packet_burst(7, 63));
	packet_order(11, 40);
	assert(l1.tx_level == 9 && l1.dm_ta == 3 && access_burst(0x10, 9));
	assert(packet_burst(11, 40));

	/* A new access forgets the advance, as leaving the cell does. */
	packet_order(11, GSM_L1_PDCH_TA_NONE);
	assert(!packet_burst(11, 40));
	packet_order(11, 40);
	struct gsm_l1_msg scan = {.type = GSM_L1_PM_REQ};
	l1_sched_apply(&scan);
	l1.mode = L1_MODE_CAMP;
	assert(!packet_burst(11, 40));
}

/* The packet channel from here to frame end, on a cell received at power_x8. Each frame's transmit
 * window goes to heard[]. */
static struct {
	bool on, normal;
	uint8_t pcl, block; /* the second octet of the block sent */
	unsigned ta;
	uint16_t rx, tx; /* carriers */
} heard[400];
static uint32_t heard_from;
static unsigned confirmed;
static uint32_t confirmed_fn;
static struct gsm_l1_msg report; /* the last levels of the neighbours */

static void packet_frames(uint32_t end, unsigned power_x8) {
	for (; l1.fn < end; l1.fn++, l1.frames++) {
		unsigned before = sent.windows;

		l1_collect_monitor();
		packet_there = l1_pdch_block_start(l1.fn);
		l1_pdch_frame_start();
		if (mon.on)
			mon_frame();
		level_word = (uint16_t)(fake_level(power_x8, receive_gain) * 4);
		l1_pdch_window(0);
		uint32_t at = l1.fn + 1 - heard_from;
		assert(at < 400);
		heard[at].on = sent.windows != before;
		heard[at].normal = sent.normal;
		heard[at].pcl = sent.pcl;
		heard[at].ta = sent.ta;
		for (unsigned i = 0; i < L1_PDCH_TX_SLOTS; i++)
			if (l1.pdch_tx[i].slot.active && l1.fn + 1 - l1.pdch_tx[i].fn < 4)
				heard[at].block = l1.pdch_tx[i].slot.block[1];
		heard[at].rx = received_arfcn;
		heard[at].tx = transmitted_arfcn;
		struct gsm_l1_msg ind;
		while (l1_ring_get(&l1.ind, &ind)) {
			if (ind.type == GSM_L1_NEIGH_PM_IND)
				report = ind;
			if (ind.type != GSM_L1_PDCH_UL_CONF)
				continue;
			confirmed++;
			confirmed_fn = ind.pdch_conf.fn;
		}
	}
	packet_there = false;
}

static void uplink(uint32_t fn, uint8_t len, uint8_t a, uint8_t b) {
	struct gsm_l1_msg m = {.type = GSM_L1_PDCH_UL_REQ,
	                       .pdch_ul = {.tn = l1.pdch_tn, .fn = fn, .len = len, .block = {a, b}}};
	l1_sched_apply(&m);
}

/* Four bursts from fn and none beside them. */
static bool four(uint32_t fn, bool normal, uint8_t pcl, unsigned ta) {
	for (uint32_t f = fn - 4; f < fn + 8; f++) {
		bool on = f >= fn && f < fn + 4;

		if (heard[f - heard_from].on != on)
			return false;
		if (on && (heard[f - heard_from].normal != normal || heard[f - heard_from].pcl != pcl ||
		           heard[f - heard_from].ta != ta))
			return false;
	}
	return true;
}

static bool silent(uint32_t fn) {
	for (uint32_t f = fn; f < fn + 4; f++)
		if (heard[f - heard_from].on)
			return false;
	return true;
}

/* A network without the advance polls for access bursts to measure it (TS 44.060 11.2.2, TS 45.010
 * 6.6): they go out at the packet power with the advance 0, while the blocks wait for its answer. */
static void check_access_ack(void) {
	struct gsm_l1_msg channel = {.type = GSM_L1_PDCH_REQ,
	                             .pdch_req = {.tn = 7, .uplink = true, .start_fn = UINT32_MAX}};

	camp(GSM_L1_BAND_GSM900, 30);
	l1.dsp_ready = true;
	l1.fn = heard_from = 3120;
	packet_order(7, GSM_L1_PDCH_TA_NONE);
	l1_sched_apply(&channel);
	packet_frames(3158, 480);
	uplink(3163, 1, 0x7F, 0); /* CTRL_ACK 3; as a block it would be the filler */
	packet_frames(3171, 480);
	assert(four(3163, false, 7, 0) && staged_len == 1 && staged[0] == 0x7F);
	uplink(3176, 23, 0x40, 0x07);
	packet_frames(3184, 480);
	assert(silent(3176)); /* a normal burst has no advance to go by */
	uplink(3189, 2, 0xFC, 0x07);
	packet_frames(3197, 480);
	assert(four(3189, false, 7, 0) && staged_len == 2 && staged[0] == 0xFC && staged[1] == 0x07);

	/* PACKET POWER CONTROL/TIMING ADVANCE answers with the value. */
	packet_order(GSM_L1_PDCH_POWER_KEEP, 12);
	uplink(3202, 23, 0x40, 0x07);
	packet_frames(3210, 480);
	assert(four(3202, true, 7, 12) && staged_len == 23);
	uplink(3215, 1, 0x7F, 0);
	packet_frames(3223, 480);
	assert(four(3215, false, 7, 0)); /* an access burst has none even now */

	/* At -60 dBm all the while; then every other burst 4 dB lower: 16/3 dB^2 from the mean. */
	struct gsm_l1_pdch_quality q;
	gsm_l1_pdch_quality(&q);
	assert(q.c_value == 50 && q.sign_var == 0);
	while (l1.fn < 3275) {
		packet_frames(l1.fn + 1, l1.fn & 1 ? 480 : 512);
		if (l1.fn == 3249)
			gsm_l1_pdch_quality(&q);
	}
	gsm_l1_pdch_quality(&q);
	assert(q.sign_var == 21 && q.c_value < 50 && q.c_value > 46);
	packet_frames(3301, 480);

	/* Alpha 0.5 and gamma 20 dB at -60 dBm: 25 dBm, level 9; the access bursts alike. */
	struct gsm_l1_msg power = {.type = GSM_L1_PDCH_PARAM_REQ,
	                           .pdch_param = {.timing_advance = GSM_L1_PDCH_TA_KEEP,
	                                          .tx_power = GSM_L1_PDCH_POWER_KEEP, .has_power = true}};
	memset(&power.pdch_param.power, GSM_L1_PDCH_POWER_KEEP, sizeof(power.pdch_param.power));
	power.pdch_param.power.alpha = 5;
	power.pdch_param.power.gamma[7] = 10;
	l1_sched_apply(&power);
	uplink(3306, 23, 0x40, 0x07);
	packet_frames(3314, 480);
	assert(four(3306, true, 9, 12));
	uplink(3319, 1, 0x7F, 0);
	packet_frames(3327, 480);
	assert(four(3319, false, 9, 0));

	/* The next access's assignment starts from the cell's limit again. */
	packet_order(7, 12);
	uplink(3332, 23, 0x40, 0x07);
	packet_frames(3340, 480);
	assert(four(3332, true, 7, 12));

	/* Without the phone's calibration the level says nothing: MS_TXPWR_MAX_CCH. */
	l1_sched_apply(&power);
	l1.cell.arfcn = 31;
	fake_uncalibrated = true;
	packet_frames(3392, 480);
	uplink(3397, 23, 0x40, 0x07);
	packet_frames(3405, 480);
	assert(four(3397, true, 7, 12));
	fake_uncalibrated = false;
	l1_pdch_reset();
}

static void interference_channel(uint16_t arfcn, uint8_t tn, uint8_t n_avg) {
	struct gsm_l1_msg channel = {.type = GSM_L1_PDCH_REQ,
	                             .pdch_req = {.tn = tn, .uplink = true, .start_fn = UINT32_MAX,
	                                          .assignment = {.fixed = true, .carrier = {.band = GSM_L1_BAND_GSM900, .arfcn = arfcn}}}};
	struct gsm_l1_msg power = {.type = GSM_L1_PDCH_PARAM_REQ,
	                           .pdch_param = {.timing_advance = 12, .tx_power = 7, .has_power = true}};

	memset(&power.pdch_param.power, GSM_L1_PDCH_POWER_KEEP, sizeof(power.pdch_param.power));
	power.pdch_param.power.cell_alpha = 0;
	power.pdch_param.power.t_avg_w = power.pdch_param.power.t_avg_t = 0;
	power.pdch_param.power.pb = power.pdch_param.power.pc_meas_chan = 0;
	power.pdch_param.power.n_avg_i = n_avg;
	l1_sched_apply(&power);
	l1_sched_apply(&channel);
}

/* The two frames without a block measure the carrier on up to four timeslots; the stronger of the two
 * counts, and I_LEVEL compares it with C (TS 45.008 10.3, EL71 A0B1BF04). */
static void check_interference(bool late) {
	struct gsm_l1_pdch_quality q;

	memset(&mon, 0, sizeof(mon));
	mon.on = true;
	mon.late = late;
	memset(fake_gain, 0, sizeof(fake_gain));
	mon.index = UINT16_MAX;
	memcpy(mon.power_x8, (uint16_t[]){640, 720, 480, 560}, sizeof(mon.power_x8));
	camp(GSM_L1_BAND_GSM900, 30);
	l1.dsp_ready = true;
	l1.rxlev = 50; /* C: -60 dBm */
	l1.fn = heard_from = 3120;
	l1.frames = 1;
	interference_channel(60, 2, 0);
	packet_frames(3135, 480);
	gsm_l1_pdch_quality(&q);
	for (unsigned i = 0; i < 8; i++)
		assert(q.i_level[i] == 0xFF); /* one frame isn't enough */
	mon.power_x8[1] = 800; /* the frame before's is the stronger */
	mon.power_x8[3] = 520;
	packet_frames(3149, 480);
	gsm_l1_pdch_quality(&q);
	assert(!memcmp(q.i_level, (uint8_t[]){0xFF, 0xFF, 11, 15, 1, 3, 0xFF, 0xFF}, 8));
	assert(mon.frames[12] == 1 && mon.frames[25] == 1);
	uplink(3163, 23, 0x40, 0x07);
	packet_frames(3172, 480);
	assert(four(3163, true, 7, 12));

	/* The next transfer on the timeslot soon after has them at once, another timeslot not. */
	l1_pdch_reset();
	l1.fn = 3172;
	interference_channel(60, 2, 0);
	gsm_l1_pdch_quality(&q);
	assert(q.i_level[2] == 11);
	l1_pdch_reset();
	interference_channel(60, 3, 0);
	gsm_l1_pdch_quality(&q);
	assert(q.i_level[2] == 0xFF && q.i_level[3] == 0xFF);

	/* Timeslot 7 is the last. No result: no value, and the old ones don't come back. */
	l1_pdch_reset();
	interference_channel(60, 7, 0);
	packet_frames(3204, 480);
	gsm_l1_pdch_quality(&q);
	assert(!memcmp(q.i_level, (uint8_t[]){0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 11}, 8));
	l1.frames += 27;
	l1_pdch_reset();
	interference_channel(60, 7, 0);
	mon.lost = true;
	packet_frames(3260, 480);
	gsm_l1_pdch_quality(&q);
	assert(q.i_level[7] == 0xFF);
	mon.lost = false;

	/* The BCCH carrier is sent on every timeslot: it says nothing about interference. */
	l1_pdch_reset();
	memset(mon.frames, 0, sizeof(mon.frames));
	interference_channel(30, 2, 0);
	packet_frames(3300, 480);
	gsm_l1_pdch_quality(&q);
	assert(q.i_level[2] == 0xFF && !mon.frames[12] && !mon.frames[25]);
	l1_pdch_reset();
	memset(&mon, 0, sizeof(mon));
}

/* The serving cell and the neighbours take turns on the packet channel, also while blocks go out, and
 * are reported every 52-multiframe (EL71 A0B1D5B4). */
static void check_packet_neighbours(uint16_t arfcn) {
	struct gsm_l1_msg nb = {.type = GSM_L1_NEIGH_PM_REQ,
	                        .neigh_pm_req = {.n = 10, .slots = {60, 61, 62, 63, 64, 65, 66, 67, 68, 69}}};

	memset(&mon, 0, sizeof(mon));
	mon.on = true;
	mon.index = UINT16_MAX;
	memcpy(mon.power_x8, (uint16_t[]){640, 640, 640, 640}, sizeof(mon.power_x8));
	memset(fake_gain, 0, sizeof(fake_gain));
	camp(GSM_L1_BAND_GSM900, 30);
	l1.dsp_ready = true;
	l1.fn = heard_from = 3120;
	l1.frames = 1;
	l1_sched_apply(&nb);
	interference_channel(arfcn, 2, 0);
	packet_frames(3173, 480);
	report.type = 0;
	for (uint32_t u = 3185; u < 3224; u += 4) {
		if (u % 13 == 12)
			u++;
		packet_frames(u - 10, 480);
		uplink(u, 23, 0x40, 0x07);
	}
	packet_frames(3223, 480);
	assert(heard[3198 - heard_from].on && heard[3202 - heard_from].on && !report.type);
	packet_frames(3226, 480);
	assert(report.type == GSM_L1_NEIGH_PM_IND && report.neigh_pm_ind.n == 11);
	assert(report.neigh_pm_ind.cells[0].c.arfcn == 30 && report.neigh_pm_ind.cells[0].rxlev == 50);
	assert(l1.rxlev == 50);
	for (unsigned i = 1; i < 11; i++)
		assert(report.neigh_pm_ind.cells[i].c.arfcn == 59 + i &&
		       report.neigh_pm_ind.cells[i].rxlev == 50 - i);
	l1_pdch_reset();
	memset(&mon, 0, sizeof(mon));
}

/* With an index the phone measures itself on the PTCCH, and its blocks take the advance from there. */
static void check_continuous_advance(void) {
	struct gsm_l1_msg index = {.type = GSM_L1_PDCH_PARAM_REQ,
	                           .pdch_param = {.timing_advance = GSM_L1_PDCH_TA_KEEP,
	                                          .tx_power = GSM_L1_PDCH_POWER_KEEP,
	                                          .has_ptcch = true, .ptcch = {.index = 1, .tn = 2, .wide = true}}};

	memset(&ptcch, 0, sizeof(ptcch));
	camp(GSM_L1_BAND_GSM900, 30);
	l1.dsp_ready = true;
	l1.bsic = 21;
	l1.fn = heard_from = 3328; /* slot 0 of the round */
	interference_channel(30, 2, 0);
	l1_sched_apply(&index);
	packet_frames(3380, 480);
	/* Slot 1: an access burst without an advance, in its frame alone. */
	for (uint32_t fn = 3350; fn < 3380; fn++)
		assert(heard[fn - heard_from].on == (fn == 3366));
	assert(!heard[3366 - heard_from].normal && !heard[3366 - heard_from].ta && heard[3366 - heard_from].pcl == 7);
	assert(ptcch.bursts == 1 && ptcch.bsic == 21 && ptcch.wide && !ptcch.cleared);
	/* Slots 4 to 7 are bad; the next block is good, and the next burst has its advance. */
	packet_frames(3530, 480);
	assert(ptcch.cleared == 1 && ptcch.asked == 1 && l1.pdch_ta == 12);
	ptcch.good = true;
	ptcch.octet = 33;
	packet_frames(3627, 480);
	assert(ptcch.cleared == 2 && l1.pdch_ta == 12);
	uplink(3635, 23, 0x40, 0x07);
	packet_frames(3645, 480);
	assert(four(3635, true, 7, 33));
	packet_frames(3726, 480);
	assert(ptcch.bursts == 1 && ptcch.cleared == 2);

	/* A new access has no advance and no index. */
	packet_order(7, GSM_L1_PDCH_TA_NONE);
	assert(l1.ptcch.index == GSM_L1_PDCH_TAI_NONE);
	l1_pdch_reset();
}

static void packet_channel(void) {
	struct gsm_l1_msg channel = {.type = GSM_L1_PDCH_REQ,
	                             .pdch_req = {.tn = 7, .uplink = true, .start_fn = UINT32_MAX}};

	camp(GSM_L1_BAND_GSM900, 30);
	l1.dsp_ready = true;
	l1.fn = heard_from = 3120;
	packet_order(7, 12);
	l1_sched_apply(&channel);
	packet_frames(3150, 480);
	confirmed = 0;
}

/* A poll reserves its own block: an answer that misses the record, two frames before, is dropped and
 * confirmed with its frame (EL71 A0A6D508). */
static void check_late_control(void) {
	packet_channel();
	packet_frames(3161, 480);
	uplink(3163, 23, 0x40, 0x07);
	packet_frames(3172, 480);
	assert(four(3163, true, 7, 12) && confirmed == 1 && confirmed_fn == 3163);
	l1_pdch_reset();

	for (uint8_t len = 1; len <= 23; len += 22) {
		packet_channel();
		packet_frames(3162, 480);
		uplink(3163, len, len == 1 ? 0x7F : 0x40, 0x07);
		uplink(3167, 23, 0x40, 0x08); /* the next poll's answer, in time */
		packet_frames(3167, 480);
		assert(silent(3163) && confirmed == 1 && confirmed_fn == 3163);
		packet_frames(3190, 480);
		assert(four(3167, true, 7, 12) && staged[1] == 0x08);
		assert(silent(3172) && silent(3176) && silent(3180));
		assert(confirmed == 2 && confirmed_fn == 3167 && l1.pdch_stat.tx_late == 1);
		l1_pdch_reset();
	}
}

/* A new USF starts the DSP's channel again in the frame before a block. A control block whose record
 * was written the frame before keeps it and its block (EL71 A0A6DC50, A0BAF468). */
static void check_usf_change(void) {
	struct gsm_l1_msg usf = {.type = GSM_L1_PDCH_REQ,
	                         .pdch_req = {.tn = 7, .uplink = true, .usf_assigned = true, .usf = 3,
	                                      .start_fn = UINT32_MAX}};

	for (uint32_t at = 3159; at <= 3164; at++) {
		packet_channel();
		packet_frames(3156, 480);
		uplink(3163, 23, 0x40, 0x07);
		packet_frames(at, 480);
		pdch_fn = 0;
		l1_sched_apply(&usf);
		packet_frames(3163, 480);
		assert(cleared_fn < 3161);
		assert(pdch_fn == (at < 3163 ? 3163 : 0));
		packet_frames(3180, 480);
		assert(four(3163, true, 7, 12) && confirmed == 1 && confirmed_fn == 3163);
		l1_pdch_reset();
	}
}

/* The packet channel on ARFCN 60, timeslot 2, USF 3 and TSC 4, from which an assignment moves it. */
static struct gsm_l1_msg change_order(uint16_t arfcn, uint8_t tsc, uint8_t usf, uint32_t start) {
	return (struct gsm_l1_msg){
	        .type = GSM_L1_PDCH_REQ,
	        .pdch_req = {.tn = 2, .tsc = tsc, .uplink = true, .usf_assigned = usf < 8, .usf = usf,
	                     .ul_ref = 1, .start_fn = start,
	                     .assignment = {.fixed = true, .carrier = {GSM_L1_BAND_GSM900, arfcn}}}};
}

static void change_start(void) {
	struct gsm_l1_msg from = change_order(60, 4, 3, UINT32_MAX);

	camp(GSM_L1_BAND_GSM900, 30);
	l1.dsp_ready = true;
	l1.fn = heard_from = 3120;
	memset(heard, 0, sizeof(heard));
	packet_order(7, GSM_L1_PDCH_TA_NONE);
	packet_order(GSM_L1_PDCH_POWER_KEEP, 12);
	l1_sched_apply(&from);
	packet_frames(3150, 480);
	assert(pdch_tsc == 4 && pdch_usf == 3);
	data_expected = data_granted = true;
	confirmed = 0;
	pdch_commands = 0;
}

static void change_end(void) {
	data_expected = data_granted = false;
	l1_pdch_reset();
}

/* Every frame of [from, to) on the carriers before and after the start. */
static bool carriers(uint32_t from, uint32_t start, uint32_t to, uint16_t before, uint16_t after) {
	for (uint32_t f = from; f < to; f++) {
		uint16_t want = f < start ? before : after;

		if (heard[f - heard_from].rx != want || (heard[f - heard_from].on && heard[f - heard_from].tx != want))
			return false;
	}
	return true;
}

static bool sent_block(uint32_t fn, uint8_t mark, unsigned ta) {
	for (uint32_t f = fn; f < fn + 4; f++)
		if (!heard[f - heard_from].on || heard[f - heard_from].block != mark || heard[f - heard_from].ta != ta)
			return false;
	return true;
}

static struct gsm_l1_msg start_param(uint32_t start, uint8_t ta, uint8_t index) {
	return (struct gsm_l1_msg){
	        .type = GSM_L1_PDCH_PARAM_REQ,
	        .pdch_param = {.timing_advance = ta, .tx_power = GSM_L1_PDCH_POWER_KEEP, .starts = true,
	                       .start_fn = start, .has_ptcch = true, .ptcch = {.index = index, .tn = 2}}};
}

/* A new carrier, training sequence, USF, advance and index on the timeslot in use wait for their
 * frame; the poll of the assignment is answered before it on the old channel. The old allocation's
 * data ends there, the new one's starts there, and no block between the two goes out. */
static void check_change(uint16_t arfcn, uint8_t tsc, uint8_t usf) {
	const uint32_t start = 3189; /* 3176 polled, 3189 = 13 x 245 + 4 */
	struct gsm_l1_msg to = change_order(arfcn, tsc, usf, start), params = start_param(start, 20, 0);

	change_start();
	uplink(3154, 23, 0, 0x11);
	packet_frames(3158, 480);
	l1_sched_apply(&params);
	l1_sched_apply(&to);
	uplink(3176, 23, 0x40, 0x22);
	uplink(3180, 23, 0, 0x33);
	packet_frames(3179, 480);
	uplink(3185, 23, 0, 0x44); /* the old allocation's last block */
	uplink(start, 23, 0, 0x55);
	packet_frames(3182, 480);
	l1_sched_apply(&to); /* the state machine's second order, a few frames before */
	assert(l1.packet.carrier.arfcn == 60);
	packet_frames(3210, 480);
	assert(carriers(3151, start, 3210, 60, arfcn));
	assert(sent_block(3154, 0x11, 12) && sent_block(3176, 0x22, 12) && sent_block(3180, 0x33, 12));
	assert(sent_block(3185, 0x44, 12));
	assert(silent(start) && sent_block(3193, 0x55, 20) && silent(3198) && silent(3202));
	assert(pdch_commands == (tsc != 4 || usf != 3) && (!pdch_commands || pdch_fn == start));
	assert(pdch_tsc == tsc && pdch_usf == usf);
	change_end();
}

/* Data of the old allocation that got no block before the start never goes out. */
static void check_change_drops_data(void) {
	struct gsm_l1_msg to = change_order(61, 4, 3, 3189);

	change_start();
	data_granted = false;
	packet_frames(3158, 480);
	l1_sched_apply(&to);
	uplink(3172, 23, 0, 0x44);
	packet_frames(3188, 480);
	data_granted = true;
	packet_frames(3230, 480);
	assert(carriers(3151, 3189, 3230, 60, 61));
	for (uint32_t f = 3151; f < 3230; f++)
		assert(!heard[f - heard_from].on);
	change_end();
}

/* An order without a start, for what goes on until then, leaves the change alone; without one to
 * come it cancels it, with its advance and index. */
static void check_change_kept(bool kept) {
	struct gsm_l1_msg to = change_order(61, 5, 6, 3189), now = change_order(60, 4, 8, UINT32_MAX);
	struct gsm_l1_msg params = start_param(3189, 20, 2);

	change_start();
	packet_frames(3158, 480);
	l1_sched_apply(&params);
	l1_sched_apply(&to);
	now.pdch_req.changes = kept;
	now.pdch_req.change_fn = 3189;
	l1_sched_apply(&now); /* the uplink ends before the change */
	uplink(3180, 23, 0, 0x33);
	packet_frames(3185, 480);
	assert(pdch_usf == L1_PDCH_NO_USF && silent(3180));
	uplink(3198, 23, 0x40, 0x22);
	packet_frames(3210, 480);
	assert(carriers(3151, 3189, 3210, 60, kept ? 61 : 60) && sent_block(3198, 0x22, kept ? 20 : 12));
	assert(l1.ptcch.index == (kept ? 2 : GSM_L1_PDCH_TAI_NONE));
	assert(pdch_usf == (kept ? 6 : L1_PDCH_NO_USF));
	if (kept) {
		/* The same order late, when the change is made: it is void, or it would go back. */
		l1_sched_apply(&now);
		packet_frames(3230, 480);
		assert(carriers(3210, 0, 3230, 60, 61) && pdch_usf == 6);
	}
	change_end();
}

/* The release ends a change to come, and nothing of it is left for the next channel. */
static void check_change_released(void) {
	struct gsm_l1_msg to = change_order(61, 5, 6, 3240), off = {.type = GSM_L1_PDCH_REQ};
	struct gsm_l1_msg params = start_param(3240, 20, 2), from = change_order(60, 4, 3, UINT32_MAX);

	change_start();
	l1_sched_apply(&params);
	l1_sched_apply(&to);
	off.pdch_req.tn = GSM_L1_PDCH_NONE;
	l1_sched_apply(&off);
	packet_frames(3180, 480);
	assert(l1.pdch_tn == GSM_L1_PDCH_NONE);
	l1_sched_apply(&from);
	packet_frames(3260, 480);
	assert(carriers(3200, 3260, 3260, 60, 0) && l1.pdch_ta == 12 && l1.ptcch.index == GSM_L1_PDCH_TAI_NONE);
	change_end();
}

/* A frame of a dedicated control channel, in the order of the two interrupts. */
static void control_frame(void) {
	l1_select_dedicated(&l1, l1.fn + 1);
	l1_camp_frame_tx();
	l1_camp_frame_start();
	l1_sched_camp_frame(0);
	pipe_full = false;
	l1.rx_bursts = 0;
	l1.fn++;
	l1.frames++;
}

/* DM_EST's BB_OFF fills the command pipe in the frame CCH_TX is due in: the block is started only
 * with its command, from the mid-frame step or in the channel's next block. After an answered one
 * the next block has a fill frame. */
static void check_refused_block(bool answered) {
	struct gsm_l1_msg est = {.type = GSM_L1_DM_EST_REQ,
	                         .dm_est = {.chan_nr = GSM_L1_CHAN_SDCCH8(0) | 1, .tsc = 3}};
	struct gsm_l1_msg sabm = {.type = GSM_L1_DATA_REQ,
	                          .data_req = {.chan_nr = GSM_L1_CHAN_SDCCH8(0) | 1}};
	const uint32_t block = 51 * 100 + 15;

	camp(GSM_L1_BAND_GSM900, 30);
	l1.dsp_ready = true;
	l1.fn = block - 1;
	pipe_one = true;
	pipe_full = false;
	cch_tx = 0;
	l1_sched_apply(&est);
	l1_sched_apply(&sabm);
	unsigned before = sent.windows;
	l1_select_dedicated(&l1, l1.fn + 1);
	l1_camp_frame_tx();
	assert(!cch_tx && l1.tx_dcch.pending && !l1.tx_dcch.active);
	pipe_full = !answered;
	l1_camp_frame_start();
	assert(cch_tx == answered && l1.tx_dcch.pending == !answered);
	l1_sched_camp_frame(0);
	pipe_full = false;
	l1.fn++;
	l1.frames++;
	while (l1.fn < block + 10)
		control_frame();
	assert(sent.windows == before + (answered ? 4 : 0));
	while (l1.fn < block + 61)
		control_frame();
	assert(cch_tx == 1u + answered && cch_tx_fn == block + 51);
	assert(sent.windows == before + 4u * cch_tx && !l1.tx_dcch.pending);
	pipe_one = false;
}

/* A reset out of the camp publishes the idle window at once, in the bank that isn't running. */
static void check_reset_window(void) {
	struct gsm_l1_msg reset = {.type = GSM_L1_RESET_REQ};

	camp(GSM_L1_BAND_GSM900, 30);
	l1.bank = 1;
	l1_sched_apply(&reset);
	assert(l1.reset_wait == 1);
	idles = 0;
	l1_sched_frame();
	assert(l1.mode == L1_MODE_CAMP && !idles);
	l1.block_read = true;
	l1_sched_frame();
	assert(l1.mode == L1_MODE_IDLE && idles == 1 && idle_bank == 0);
	l1_sched_frame();
	assert(idles == 2 && idle_bank == 1);
}

/* The phone's power classes bound the cell's level as in calls (class 4 low band, 1 high band). */
static void check_classes(void) {
	static const struct {
		uint8_t band, order, pcl;
	} want[] = {
		{GSM_L1_BAND_GSM900, 0, 5}, {GSM_L1_BAND_GSM900, 31, 19}, {GSM_L1_BAND_GSM850, 2, 5},
		{GSM_L1_BAND_DCS1800, 0, 0}, {GSM_L1_BAND_DCS1800, 29, 0}, {GSM_L1_BAND_DCS1800, 16, 15},
		{GSM_L1_BAND_PCS1900, 30, 0}, {GSM_L1_BAND_PCS1900, 4, 4},
	};
	for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
		camp(want[i].band, 600);
		packet_order(want[i].order, 5);
		assert(access_burst(0x70, want[i].pcl));
		assert(packet_burst(want[i].pcl, 5));
	}
}

/* A monitor published now runs in the next frame, and its level is read at the start of the one after. */
static struct {
	struct gsm_l1_channel c;
	uint16_t gain;
} ran[4];

static void monitor_published(void) {
	ran[(l1.frames + 2u) & 3u].c = monitored;
	ran[(l1.frames + 2u) & 3u].gain = monitor_gain;
}

/* A call: the serving and assigned carriers' levels with their windows' gains, a neighbour's with its
 * own (EL71 A0BEC336, A0BB4CD8). Each of the two is received at a known power whatever the gain, so
 * a level read with another's gain or without one shows in the RXLEV. */
static void check_call_levels(uint8_t nr, uint8_t mode, uint16_t arfcn) {
	enum { SERVING_X8 = 480, NEIGHBOUR_X8 = 640 };
	bool traffic = gsm_l1_traffic(nr);
	struct gsm_l1_msg est = {.type = GSM_L1_DM_EST_REQ,
	                         .dm_est = {.chan_nr = nr, .tsc = 3, .tch_mode = mode,
	                                    .assignment = {.fixed = true,
	                                                   .carrier = {GSM_L1_BAND_GSM900, arfcn}}}};
	struct gsm_l1_msg nb = {.type = GSM_L1_NEIGH_PM_REQ, .neigh_pm_req = {.n = 1, .slots = {60}}};
	unsigned int sum = 0, count = 0;

	camp(GSM_L1_BAND_GSM900, 30);
	fake_gain[30] = 20;
	fake_gain[60] = 13;
	l1.dsp_ready = true;
	l1.fn = 1040;
	l1_sched_apply(&est);
	l1_sched_apply(&nb);
	assert(l1.nb_n == 1);
	monitor_gain = 0;
	receive_gain = 0;
	for (unsigned i = 0; i < 416; i++, l1.fn++, l1.frames++) {
		const struct l1_due_monitor *due = &l1.monitor[l1.frames & 3u];
		if (due->valid && due->due == l1.frames) {
			struct gsm_l1_channel c = ran[l1.frames & 3u].c;
			assert(c.arfcn == (due->slot == L1_NB_SERVING ? 30 : 60));
			monitor_level = fake_level(c.arfcn == 30 ? SERVING_X8 : NEIGHBOUR_X8, ran[l1.frames & 3u].gain);
		}
		unsigned before = l1.nb[0].count, was = l1.nb[0].sum;
		l1_collect_monitor();
		if (l1.nb[0].count == before + 1) {
			sum += l1.nb[0].sum - was;
			count++;
		}
		monitor_level = L1_LEVEL_NONE;
		l1_select_dedicated(&l1, l1.fn + 1);
		l1_tch_frame_start();
		level_word = (uint16_t)(fake_level(SERVING_X8, receive_gain) * 4);
		block_there = l1.rx_bursts && l1.fn >= l1.rx_fn + 3;
		if (traffic)
			(void)l1_tch_frame_step(0);
		else
			l1_sched_camp_frame(0);
		monitor_published();
	}
	block_there = false;
	assert(count > 10 && sum / count == l1_agc_rxlev(NEIGHBOUR_X8));
	assert(l1.rxlev == l1_agc_rxlev(SERVING_X8));
	if (traffic)
		assert(gsm_l1_tch_rxlev() == (50 | 50 << 8));
	struct gsm_l1_msg end = {.type = GSM_L1_DM_REL_REQ};
	l1_sched_apply(&end);
}

/* The serving carrier's monitors count in its gain with the bursts, and only a burst moves it (EL71
 * A0B1D476, A0BB4CD8, A0BEC37C). Its bursts read 30 above its monitors here, as the DSP's do. */
static void check_serving_monitors(uint8_t nr, uint8_t mode, uint8_t neighbours, uint16_t first) {
	enum { MONITOR_X8 = 340, ABOVE = 30, START = 20 }; /* at START the monitors are at the reference */
	struct gsm_l1_msg est = {.type = GSM_L1_DM_EST_REQ,
	                         .dm_est = {.chan_nr = nr, .tsc = 3, .tch_mode = mode,
	                                    .assignment = {.fixed = true,
	                                                   .carrier = {GSM_L1_BAND_GSM900, 30}}}};
	struct gsm_l1_msg nb = {.type = GSM_L1_NEIGH_PM_REQ, .neigh_pm_req = {.n = neighbours}};
	unsigned int monitors[2] = {0}, bursts = 0, moves = 0;
	int32_t sum = 0, n = 0;

	camp(GSM_L1_BAND_GSM900, 30);
	fake_gain[30] = START;
	for (unsigned i = 0; i < neighbours; i++) {
		nb.neigh_pm_req.slots[i] = (uint16_t)(first + i);
		if (first + i != 30)
			fake_gain[first + i] = START;
	}
	l1.dsp_ready = true;
	l1.fn = 1040;
	l1_sched_apply(&est);
	l1_sched_apply(&nb);
	receive_gain = 0;
	for (unsigned i = 0; i < 416; i++, l1.fn++, l1.frames++) {
		const struct l1_due_monitor *due = &l1.monitor[l1.frames & 3u];
		uint16_t gain = fake_gain[30];

		if (due->valid && due->due == l1.frames) {
			bool cell = ran[l1.frames & 3u].c.arfcn == 30;
			assert(ran[l1.frames & 3u].gain == due->gain);
			monitor_level = fake_level(MONITOR_X8, due->gain);
			monitors[cell]++;
			if (cell && due->gain == gain) {
				sum += monitor_level;
				n++;
			}
		}
		l1_collect_monitor();
		assert(fake_gain[30] == gain);
		monitor_level = L1_LEVEL_NONE;
		l1_select_dedicated(&l1, l1.fn + 1);
		l1_tch_frame_start();
		unsigned int measured = fake_measured.n;
		uint16_t used = receive_gain;
		uint16_t burst = (uint16_t)(fake_level(MONITOR_X8, used) + ABOVE);
		level_word = (uint16_t)(burst * 4);
		block_there = l1.rx_bursts && l1.fn >= l1.rx_fn + 3;
		if (gsm_l1_traffic(nr))
			(void)l1_tch_frame_step(0);
		else
			l1_sched_camp_frame(0);
		monitor_published();
		if (level_word == burst * 4) { /* not a burst's frame: not taken */
			assert(fake_gain[30] == gain);
			continue;
		}
		if (used == gain) {
			sum += burst;
			n++;
		}
		bursts++;
		if (fake_measured.n == measured) {
			assert(bursts < 14);
			continue;
		}
		/* A traffic channel's first frame counts without a level. */
		assert(bursts == 14 || (!moves && bursts == 13));
		assert(fake_measured.c.arfcn == 30 && fake_measured.used == gain && fake_measured.level == sum / n);
		sum = n = 0;
		bursts = 0;
		moves++;
	}
	block_there = false;
	assert(moves >= 2 && monitors[1]);
	if (!neighbours)
		assert(!monitors[0] && fake_gain[30] < START + ABOVE / 4);
	else if (first != 30)
		assert(monitors[0] >= monitors[1] * neighbours - neighbours &&
		       monitors[0] <= monitors[1] * neighbours + neighbours);
	struct gsm_l1_msg end = {.type = GSM_L1_DM_REL_REQ};
	l1_sched_apply(&end);
}

/* EL71 A0A6F39E: the CBCH's shift comes back in one frame. A timing correction due in that frame
 * waits for the next one. */
static void check_cbch_correction(void) {
	camp(GSM_L1_BAND_GSM900, 30);
	l1_timing_camp_frame(L1_AFC_TRACK_DEDICATED, 2);
	l1_timing_camp_frame(L1_AFC_TRACK_IDLE, 2); /* back from a channel: starts over */
	block_there = true;
	l1.rx_carrier = l1.cell;
	l1.rx_chan_nr = GSM_L1_CHAN_CCCH;
	l1.rx_bursts = 4;
	l1.rx_fn = l1.fn - 3;
	l1_sched_camp_frame(0);
	block_there = false;
	for (unsigned i = 0; i < 100; i++)
		l1_timing_camp_frame(L1_AFC_TRACK_IDLE, 2);
	l1.rx_bursts = 0;
	l1.cbch_shift = 1250;
	l1.rx_fn = l1.fn + 1 - 3;
	frame_ticks = 0;
	l1_sched_frame();
	assert(!l1.cbch_shift && frame_ticks == L1HW_TPU_FRAME_TICKS - 1250);
	l1_timing_camp_frame(L1_AFC_TRACK_IDLE, 2);
	assert(frame_ticks == L1HW_TPU_FRAME_TICKS - 1250);
	l1_sched_frame();
	l1_timing_camp_frame(L1_AFC_TRACK_IDLE, 2);
	assert(frame_ticks == L1HW_TPU_FRAME_TICKS + 40);
}

/* "Off" reaches the DSP as well, with the key left in place. */
static void check_cipher(void) {
	struct gsm_l1_msg on = {.type = GSM_L1_CRYPTO_REQ, .crypto = {.algo = 1, .key_len = 8, .key = {0x5a}}};
	struct gsm_l1_msg off = {.type = GSM_L1_CRYPTO_REQ};

	camp(GSM_L1_BAND_GSM900, 30);
	cipher_sent.count = 0;
	l1_sched_apply(&on);
	assert(cipher_sent.count == 1 && cipher_sent.algo == 1 && cipher_sent.key0 == 0x5a);
	l1_sched_apply(&off);
	assert(cipher_sent.count == 2 && cipher_sent.algo == 0 && cipher_sent.key0 == 0x5a);
}

/* n camped frames; how often the cell's gain moved. */
static unsigned radio_frames(unsigned n, bool words) {
	unsigned moves = 0;

	while (n--) {
		const struct radio_window *ran = &radio.window[l1.frames & 3u];
		uint16_t before = fake_gain[30];
		struct gsm_l1_msg ind;

		l1.frames++;
		l1.fn++;
		level_word = ran->rx && words ? (uint16_t)(radio_level(30, ran->rx_gain) * 4) : 0xFFD5;
		if (!words)
			memset(radio.window[(l1.frames - 3u) & 3u].arfcn, 0, sizeof(ran->arfcn));
		*published() = (struct radio_window){0};
		l1_sched_camp_frame(0);
		moves += fake_gain[30] != before;
		while (l1_ring_get(&l1.ind, &ind))
			if (ind.type == GSM_L1_NEIGH_PM_IND)
				for (unsigned i = 0; i < ind.neigh_pm_ind.n; i++)
					monitored.arfcn = ind.neigh_pm_ind.cells[i].c.arfcn,
					heard[monitored.arfcn].pcl = ind.neigh_pm_ind.cells[i].rxlev;
	}
	return moves;
}

static bool settled(uint16_t arfcn, unsigned power_x8) {
	int16_t level = fake_level(power_x8, fake_gain[arfcn]);
	return level >= FAKE_REF - 4 && level <= FAKE_REF + 4;
}

/* The gains of the camp follow the cell's and the neighbours' levels (EL71 A0B22A64, A0BB4D66,
 * A0B220FE), and RXLEV is the received power at any gain. */
static void check_camp_gain(void) {
	struct gsm_l1_msg nb = {.type = GSM_L1_NEIGH_PM_REQ, .neigh_pm_req.n = 2};

	camp(GSM_L1_BAND_GSM900, 30);
	l1.dsp_ready = true;
	l1.ccch_mode = GSM_L1_CCCH_NON_COMBINED;
	for (unsigned i = 0; i < 2; i++)
		nb.neigh_pm_req.slots[i] = gsm_l1_neigh_slot((struct gsm_l1_channel){GSM_L1_BAND_GSM900, 60 + i}, 0);
	l1_set_neighbours(&nb);
	memset(&radio, 0, sizeof(radio));
	radio.on = block_there = true;
	radio.power_x8[0] = 400;
	radio.power_x8[1] = 300;
	radio.power_x8[2] = 200;
	fake_gain[30] = 40;
	fake_gain[60] = fake_gain[61] = 15;

	/* From the search's gain to the level's, in one step and then no more. */
	(void)radio_frames(51, true);
	assert(settled(30, 400) && l1.rxlev == l1_agc_rxlev(400) && learnt_level == 400);
	assert(radio_frames(204 * 10, true) == 0);
	assert(receive_gain == fake_gain[30]);
	assert(settled(60, 300) && heard[60].pcl == l1_agc_rxlev(300));
	assert(settled(61, 200) && heard[61].pcl == l1_agc_rxlev(200));

	/* 20 dB up and down again: followed within a multiframe, without a swing. */
	static const unsigned step[] = {240, 400};
	for (unsigned i = 0; i < 2; i++) {
		radio.power_x8[0] = step[i];
		assert(radio_frames(51, true) <= 2 && settled(30, step[i]) && l1.rxlev == l1_agc_rxlev((int32_t)step[i]));
		assert(radio_frames(204, true) == 0);
	}

	/* Bursts alone move it too, at their block's end. */
	radio.power_x8[0] = 320;
	l1.nb_n = 0;
	l1.fn += 51 - l1.fn % 51;
	memset(l1.hist, 0, sizeof(l1.hist));
	(void)radio_frames(6, true);
	assert(settled(30, 320) && learnt_level == 320);

	/* Not while an access waits for its channel (A0B2307E). */
	uint16_t held = fake_gain[30];
	radio.power_x8[0] = 100;
	l1.afc_access = true;
	l1.fn += 51 - l1.fn % 51;
	assert(radio_frames(6, true) == 0 && fake_gain[30] == held);
	l1.afc_access = false;
	l1_camp_gain_start();

	/* Words the DSP or the ARM has marked taken say nothing. */
	radio.power_x8[0] = 100;
	assert(radio_frames(51 * 8, false) == 0);

	/* A gain from before a channel doesn't come back with its old samples. */
	struct gsm_l1_msg end = {.type = GSM_L1_DM_REL_REQ};
	radio.power_x8[0] = 320;
	l1.dm = true;
	struct l1_burst stale = {.c = l1.cell, .gain = fake_gain[30], .level = 800};
	assert(l1_call_gain_add(&stale) == 1);
	l1_sched_apply(&end);
	assert(l1_call_gain_add(&stale) == 1);
	l1_camp_gain_start();
	radio.on = block_there = false;
}

static void sync_frames(unsigned n) {
	memset(sync_uses, 0, sizeof(sync_uses));
	for (unsigned i = 0; i < n; i++) {
		struct gsm_l1_msg ind;

		l1.fn++;
		l1.frames++;
		if (l1.dm)
			l1_select_dedicated(&l1, l1.fn + 1);
		l1_tch_frame_start();
		level_word = (uint16_t)(fake_level(480, receive_gain) * 4);
		block_there = l1.rx_bursts && l1.fn >= l1.rx_fn + 3;
		if (l1.dm_tch)
			(void)l1_tch_frame_step(0);
		else
			l1_sched_camp_frame(0);
		while (l1_ring_get(&l1.ind, &ind))
			;
	}
	block_there = false;
}

static unsigned dues(unsigned n, uint8_t state) {
	unsigned count = 0;

	for (unsigned i = 0; i < n; i++) {
		bool due = false;

		l1.fn++;
		assert(l1_afc_state(&due) == state);
		count += due;
	}
	return count;
}

/* Which bursts the AFC gets, and as what (gsm-l1-rf.md fact 55). */
static void check_sync_uses(void) {
	bool due;

	camp(GSM_L1_BAND_GSM900, 30);
	l1.dsp_ready = true;
	l1.ccch_mode = GSM_L1_CCCH_NON_COMBINED;
	l1.cbch_period = l1.si3_period = 2;
	l1.paging_block = 5;
	l1.page_mode = L1_PAGE_REORG; /* every block read */
	l1.fn = 1019;
	sync_frames(1020); /* the first block is armed in the first frame's step */
	assert(sync_uses[L1_SYNC_IDLE] == 10 * 4 && l1_afc_state(&due) == L1_AFC_TRACK_IDLE);
	l1.si3_period = 0; /* no plan yet */
	l1.fn = 1019;
	sync_frames(1020);
	assert(sync_uses[L1_SYNC_IDLE] == 20 * 9 * 4 && !sync_uses[L1_SYNC_CHANNEL]);
	l1.afc_access = true;
	l1.fn = 1019;
	sync_frames(1020);
	assert(sync_uses[L1_SYNC_CHANNEL] == 20 * 10 * 4 && !sync_uses[L1_SYNC_IDLE]);
	assert(l1_afc_state(&due) == L1_AFC_TRACK_ACCESS);

	static const struct {
		uint8_t nr, mode, state;
		unsigned always, if_good; /* in 1040 or 1020 frames */
	} CHANNEL[] = {
		{GSM_L1_CHAN_SDCCH4(1), 0, L1_AFC_TRACK_DEDICATED, 10 * 12, 0},
		{GSM_L1_CHAN_SDCCH8(3) | 1, 0, L1_AFC_TRACK_DEDICATED, 10 * 12, 0},
		/* 100 bursts of 104 frames: the SACCH's 4 and the SID frame's 8 */
		{GSM_L1_CHAN_TCHF | 2, 1, L1_AFC_TRACK_TRAFFIC, 10 * 12, 10 * 88},
	};
	for (unsigned i = 0; i < sizeof(CHANNEL) / sizeof(CHANNEL[0]); i++) {
		struct gsm_l1_msg est = {.type = GSM_L1_DM_EST_REQ,
		                         .dm_est = {.chan_nr = CHANNEL[i].nr, .tsc = 3, .tch_mode = CHANNEL[i].mode,
		                                    .assignment = {.fixed = true, .carrier = {GSM_L1_BAND_GSM900, 62}}}};
		struct gsm_l1_msg end = {.type = GSM_L1_DM_REL_REQ};
		bool traffic = CHANNEL[i].state == L1_AFC_TRACK_TRAFFIC;

		camp(GSM_L1_BAND_GSM900, 30);
		l1.dsp_ready = true;
		l1.fn = 1040;
		l1_sched_apply(&est);
		sync_frames(208);
		sync_frames(traffic ? 1040 : 1020);
		assert(sync_uses[L1_SYNC_CHANNEL] == CHANNEL[i].always);
		assert(sync_uses[L1_SYNC_TRAFFIC] == CHANNEL[i].if_good);
		assert(!sync_uses[L1_SYNC_IDLE] && !sync_uses[L1_SYNC_PACKET]);
		assert(dues(1040, CHANNEL[i].state) == (traffic ? 20u : 0u));
		l1_sched_apply(&end);
	}

	packet_channel();
	memset(sync_uses, 0, sizeof(sync_uses));
	level_word = 0xFFD5; /* the packet channel's words don't ask for a level */
	l1_pdch_window(0);
	assert(sync_uses[L1_SYNC_PACKET] == 1);
	assert(dues(1040, L1_AFC_TRACK_PACKET) == 20);
	l1_pdch_reset();
}

/* n frames of a channel with its timing check; the bursts received until the first move. */
static unsigned timing_frames(unsigned n, unsigned *moves, bool shifted) {
	unsigned bursts = 0, first = 0;

	*moves = 0;
	for (unsigned i = 0; i < n; i++) {
		bool due = false;

		frame_ticks = 0;
		sync_frames(1);
		if (shifted)
			l1_frame_shift(L1HW_TPU_FRAME_TICKS + 1250);
		uint32_t shift = frame_ticks;

		bursts += sync_uses[L1_SYNC_CHANNEL] + sync_uses[L1_SYNC_TRAFFIC];
		l1_timing_camp_frame(l1_afc_state(&due), 2);
		if (shift) {
			assert(frame_ticks == shift);
			continue;
		}
		if (!frame_ticks)
			continue;
		assert(frame_ticks > L1HW_TPU_FRAME_TICKS && (frame_ticks - L1HW_TPU_FRAME_TICKS) % 2 == 0);
		if (++*moves == 1)
			first = bursts;
	}
	return first;
}

/* A channel's offset moves the frame, at that channel's rate (gsm-l1.md fact 27), and never in a
 * frame that has a timeslot shift's length. */
static void check_channel_timing(void) {
	static const struct {
		uint8_t nr, mode;
		unsigned bursts; /* 312 / the step, rounded up */
	} CHANNEL[] = {
		{GSM_L1_CHAN_SDCCH4(1), 0, 35},
		{GSM_L1_CHAN_TCHF | 2, 1, 312},
	};

	for (unsigned i = 0; i < sizeof(CHANNEL) / sizeof(CHANNEL[0]); i++) {
		struct gsm_l1_msg est = {.type = GSM_L1_DM_EST_REQ,
		                         .dm_est = {.chan_nr = CHANNEL[i].nr, .tsc = 3, .tch_mode = CHANNEL[i].mode,
		                                    .assignment = {.fixed = true, .carrier = {GSM_L1_BAND_GSM900, 62}}}};
		struct gsm_l1_msg end = {.type = GSM_L1_DM_REL_REQ};
		unsigned moves;

		camp(GSM_L1_BAND_GSM900, 30);
		l1.dsp_ready = true;
		l1.fn = 1040;
		l1_sched_apply(&est);
		unsigned first = timing_frames(1040, &moves, false);
		/* The first frame's burst starts the tracking. */
		assert(first >= CHANNEL[i].bursts && first <= CHANNEL[i].bursts + 1);
		assert(moves == 1000 / CHANNEL[i].bursts || i == 0);
		assert(timing_frames(1040, &moves, true) == 0 && moves == 0);
		(void)timing_frames(2, &moves, false);
		assert(moves == 1);
		l1_sched_apply(&end);
	}
}

/* EL71 A0BADF62: a channel on another band is sent with that band's modulator values, and the cell
 * with its own again. */
static void check_modulator(void) {
	struct gsm_l1_msg m = {.type = GSM_L1_DM_EST_REQ, .dm_est.chan_nr = GSM_L1_CHAN_SDCCH8(0) | 1,
	                       .dm_est.assignment = {.fixed = true, .carrier = {GSM_L1_BAND_DCS1800, 600}}};
	camp(GSM_L1_BAND_GSM900, 30);
	l1_camp_frame_start();
	assert(modulator_band == GSM_L1_BAND_GSM900);
	l1_sched_apply(&m);
	l1_camp_frame_start();
	assert(modulator_band == GSM_L1_BAND_DCS1800);
	m.type = GSM_L1_DM_REL_REQ;
	l1_sched_apply(&m);
	l1_camp_frame_start();
	assert(modulator_band == GSM_L1_BAND_GSM900);
}

/* Whole frames, both interrupts; the frames with the receiver's supply on. */
static unsigned rest_frames(unsigned n) {
	struct gsm_l1_msg ind;
	unsigned on = 0;

	for (unsigned i = 0; i < n; i++) {
		l1_sched_frame();
		block_there = l1.rx_bursts && l1.fn > l1.rx_fn;
		if (l1.mode == L1_MODE_CAMP) {
			l1_camp_frame_start();
			l1_sched_camp_frame(0);
			l1_rest_clock();
		}
		on += supply.switched;
		while (l1_ring_get(&l1.ind, &ind))
			;
	}
	return on;
}

static struct gsm_l1_msg requests[8];

static void camp_at_rest(bool fixed) {
	camp(GSM_L1_BAND_GSM900, 30);
	l1.req = (struct l1_ring){.slot = requests, .size = 8};
	l1.ccch_mode = GSM_L1_CCCH_NON_COMBINED;
	l1.cbch_period = l1.si3_period = 2;
	l1.paging_block = 5;
	l1.drx_bcch_fn = l1.fn; /* read just now */
	dsp_stopped = false;
	memset(&supply, 0, sizeof(supply));
	supply.switched = supply.initialised = supply.checked = true;
	supply.fixed = fixed;
	early_there = true;
	dsp_sends = 0;
	level_word = 0x100;
}

/* EL71 A098449C, A09844BE: without a job the receiver and the DSP go off, then the platform may
 * sleep; the next search finds the receiver initialised, also on a phone whose supply stays on. */
static void check_idle_sleep(bool fixed) {
	struct gsm_l1_msg scan = {.type = GSM_L1_PM_REQ, .pm_req.band = GSM_L1_BAND_ANY};

	camp_at_rest(fixed);
	l1_to_idle();
	dsp_sends = 0;
	unsigned frames = 0;
	while (!gsm_l1_sleep_frames()) {
		(void)rest_frames(1);
		assert(++frames < 16);
	}
	assert(frames > 8 && supply.switched == fixed);
	assert(dsp_sends == 2 && dsp_sent[0] == L1_CMD_BB_OFF && dsp_sent[1] == L1_CMD_IDLE);
	for (unsigned i = 0; i < 20; i++) {
		assert(gsm_l1_sleep_frames() == 457);
		gsm_l1_slept(i & 1u ? 457 : 30);
		(void)rest_frames(1);
	}
	assert(dsp_sends == 2 && !supply.rf_inits);

	/* A reset is confirmed, and a request taken, before the next sleep. */
	l1.reset_wait = 2;
	assert(!gsm_l1_sleep_frames());
	l1.reset_wait = 0;
	scans = 0;
	assert(l1_ring_put(&l1.req, &scan));
	assert(!gsm_l1_sleep_frames());
	for (frames = 0; !scans; frames++) {
		assert(frames < 4);
		(void)rest_frames(1);
		assert(scans || !gsm_l1_sleep_frames());
	}
	assert(supply.switched && supply.rf_inits == 1);

	/* Sound keeps the DSP from its IDLE: only BB_OFF. */
	camp_at_rest(fixed);
	l1_to_idle();
	dsp_sends = 0;
	sound = true;
	(void)rest_frames(20);
	assert(dsp_sends == 1 && dsp_sent[0] == L1_CMD_BB_OFF);
	sound = false;
}

/* EL71 A0A6F874, A0A6F9FA, A0A6FBA4: between two paging blocks the receiver and the DSP rest, the
 * neighbours are measured at every other wake-up, and whatever comes finds the receiver ready. */
static void check_rest(void) {
	camp_at_rest(false);
	(void)rest_frames(204);
	uint32_t blocks = l1.drx_info.blocks, rounds = l1.drx_info.rounds;
	dsp_sends = supply.offs = dsp_rested = 0;
	unsigned on = rest_frames(1020);
	assert(l1.drx_info.blocks - blocks == 10 && l1.drx_info.early[1] == l1.drx_info.blocks);
	assert(l1.drx_info.rounds - rounds == 5 && supply.offs == 10);
	/* two frames before the block, its two, and three more for the neighbours every other time */
	assert(on <= 5 * 5 + 5 * 8);
	assert(dsp_sends == 20);
	assert(dsp_stops ? dsp_rested > 1020 * 8 / 10 : !dsp_rested);
	for (unsigned i = 0; i < dsp_sends; i++)
		assert(dsp_sent[i] == (i & 1u ? L1_CMD_IDLE : L1_CMD_BB_OFF));
	/* An IDLE stops music that plays: only BB_OFF then, and nothing of it is caught up on later. */
	sound = true;
	dsp_sends = 0;
	(void)rest_frames(1020);
	assert(dsp_sends == 10);
	for (unsigned i = 0; i < dsp_sends; i++)
		assert(dsp_sent[i] == L1_CMD_BB_OFF);
	sound = false;
	(void)rest_frames(20);
	assert(dsp_sends == 10);
	varying = true;
	rounds = l1.drx_info.rounds;
	(void)rest_frames(1020);
	varying = false;
	assert(l1.drx_info.rounds - rounds == 10);

	/* An access at any point of the period, also as the receiver goes off or comes on. */
	for (unsigned at = 0; at < 102; at++) {
		struct gsm_l1_msg m = {.type = GSM_L1_RACH_REQ, .rach_req.ra = 0xE0};
		unsigned frames = 0;

		camp_at_rest(false);
		(void)rest_frames(204 + at);
		assert(l1_ring_put(&l1.req, &m));
		unsigned before = l1.pdch_stat.rach_sent;
		while (l1.pdch_stat.rach_sent == before)
			assert(rest_frames(1) <= 1 && ++frames < 12);
		assert(supply.switched && supply.initialised);
	}

	/* Over a sleep, and one a key ended early: the block is still met, and the receiver stays off
	 * until it is due. */
	camp_at_rest(false);
	(void)rest_frames(204);
	for (unsigned i = 0; i < 40; i++) {
		uint32_t left;

		blocks = l1.drx_info.blocks;
		while (!(left = gsm_l1_sleep_frames()))
			(void)rest_frames(1);
		assert(!supply.switched);
		gsm_l1_slept(i & 1u ? left / 2u + 1u : left);
		(void)rest_frames(1);
		assert(supply.switched == false || !(i & 1u) || left < 8);
		while (l1.drx_info.blocks == blocks)
			(void)rest_frames(1);
		assert(l1.rx_fn % 51u == 32u && l1.rx_fn / 51u % 2u == 0);
	}

	/* A phone whose receiver stays on: initialised again after a sleep, as its stock does. */
	camp_at_rest(true);
	(void)rest_frames(204);
	assert(supply.switched && !l1.rf_off && !supply.rf_inits);
	while (!gsm_l1_sleep_frames())
		(void)rest_frames(1);
	blocks = l1.drx_info.blocks;
	gsm_l1_slept(gsm_l1_sleep_frames());
	(void)rest_frames(5);
	assert(supply.rf_inits == 1 && l1.drx_info.blocks == blocks + 1u);

	/* No cell: off between two searches, on before the next. */
	camp_at_rest(false);
	struct gsm_l1_msg scan = {.type = GSM_L1_PM_REQ, .pm_req.band = GSM_L1_BAND_ANY};
	l1.mode = L1_MODE_IDLE;
	(void)rest_frames(20);
	assert(!supply.switched);
	scans = 0;
	assert(l1_ring_put(&l1.req, &scan));
	(void)rest_frames(4);
	assert(scans == 1 && supply.switched && supply.rf_inits == 1);
	check_idle_sleep(false);
	check_idle_sleep(true);
	memset(&supply, 0, sizeof(supply));
	early_there = block_there = false;
}

/* No window of any kind while the DSP doesn't answer. */
static void check_hung_dsp(void) {
	const struct gsm_l1_channel c = {.arfcn = 30};

	assert(l1_tx_window(c, 5));
	dsp_hung = true;
	assert(!l1_tx_window(c, 5));
	dsp_hung = false;
	assert(l1_tx_window(c, 5));
}

int main(void) {
	fake_agc_on = true;
	check_orders();
	check_cipher();
	check_classes();
	check_access_ack();
	check_late_control();
	check_interference(false);
	check_interference(true);
	check_packet_neighbours(30);
	check_packet_neighbours(90);
	check_continuous_advance();
	check_usf_change();
	check_change(61, 4, 3);
	check_change(60, 4, 6);
	check_change(61, 5, 3);
	check_change(30, 5, 6);
	check_change_drops_data();
	check_change_kept(true);
	check_change_kept(false);
	check_change_released();
	check_refused_block(true);
	check_refused_block(false);
	check_reset_window();
	check_call_levels(GSM_L1_CHAN_SDCCH4(1), 0, 30);
	check_call_levels(GSM_L1_CHAN_SDCCH8(3) | 1, 0, 62);
	check_call_levels(GSM_L1_CHAN_TCHF | 2, 1, 30);
	check_call_levels(GSM_L1_CHAN_TCHF | 3, 1, 62);
	check_call_levels(GSM_L1_CHAN_TCHH(1) | 4, 1, 62);
	check_serving_monitors(GSM_L1_CHAN_SDCCH4(0), 0, 0, 0);
	check_serving_monitors(GSM_L1_CHAN_SDCCH8(3) | 1, 0, 0, 0);
	check_serving_monitors(GSM_L1_CHAN_SDCCH4(0), 0, 4, 60);
	check_serving_monitors(GSM_L1_CHAN_SDCCH4(0), 0, 3, 30);
	check_serving_monitors(GSM_L1_CHAN_TCHF | 2, 1, 0, 0);
	check_cbch_correction();
	check_camp_gain();
	check_sync_uses();
	check_channel_timing();
	check_modulator();
	check_rest();
	dsp_stops = true;
	check_rest();
	dsp_stops = dsp_stopped = false;
	check_hung_dsp();
	return 0;
}
