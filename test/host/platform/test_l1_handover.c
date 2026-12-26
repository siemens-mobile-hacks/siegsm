/* SPDX-License-Identifier: MIT */
/*
 * Handovers between two cells whose frames start at different times and have different numbers
 * (l1_handover.c with the real scheduler, search, camp and traffic channel). Every burst sent is
 * checked against the frames of the cell it is meant for.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define l1_txpwr_ramp recorded_ramp
#include "l1_txpower.c"
#include "l1_afc.h"
#include "fake_agc.h"

#define FRAME  10000u
#define TS     1250u
#define REF    0x5Au

/* ---- the air ---- */

struct cell {
	uint16_t arfcn;
	uint8_t bsic;
	int64_t zero; /* the start of its frame 0 */
	bool on;
};
static struct cell a = {.arfcn = 30, .bsic = 0x0B}, b = {.arfcn = 62, .bsic = 0x15};

enum { NOTHING, NORMAL, ACCESS };
struct window {
	uint8_t tx, ta, pcl;
	bool rx, sch, rf_init, rf_reset;
	uint16_t tx_arfcn, rx_arfcn;
};
static struct window made, next, run;

static struct {
	int64_t start; /* of the frame that runs */
	uint32_t length;
	bool searching, initialised, access_words;
	int64_t from;      /* the FCCH window's start */
	int64_t sch_start; /* the SCH window's frame */
	uint8_t reference, rach_bsic;
	unsigned bb_off, idle, pending;
	bool tch;
	uint8_t tch_tn;
	unsigned afc_states;
} air;

static struct {
	unsigned normal, access, blocks;
	uint8_t ta, pcl;
	unsigned t3[51], f26[26];
} sent;

/* What the test expects of a burst. */
static struct channel {
	const struct cell *cell;
	bool tch;
	uint8_t tn, sub;
	uint8_t ta, pcl; /* the network's orders */
} channel;

static uint32_t frame_of(const struct cell *c, int64_t at, unsigned int tn) {
	int64_t t = at - c->zero - tn * (int64_t)TS;

	assert(t >= 0 && t % FRAME == 0);
	return (uint32_t)(t / FRAME % GSM_L1_HYPERFRAME);
}

static void burst(void) {
	assert(channel.cell && run.tx_arfcn == channel.cell->arfcn && !run.rf_init);
	assert(air.initialised);
	uint32_t fn = frame_of(channel.cell, air.start, channel.tch ? channel.tn : 0);

	sent.t3[fn % 51]++;
	sent.f26[fn % 26]++;
	sent.ta = run.ta;
	sent.pcl = run.pcl;
	if (run.tx == NORMAL) {
		sent.normal++;
		return;
	}
	assert(run.ta == 0 && air.access_words);
	assert(air.reference == REF && air.rach_bsic == channel.cell->bsic);
	air.access_words = false;
	sent.access++;
	if (channel.tch) {
		unsigned int f = (fn + 104u - 13u * channel.tn % 104u) % 26u;

		assert(f != 12 && f != 25);
	} else {
		assert((fn % 51 + 51 - (4u * channel.sub + 15u)) % 51 < 4);
	}
}

/* ---- the TPU ---- */

static l1hw_irq_handler_t on_frame, on_mid;
int l1hw_tpu_irq_attach(l1hw_irq_handler_t h, void *arg, unsigned int p) { (void)arg; (void)p; on_frame = h; return 0; }
int l1hw_tpu_mid_irq_attach(l1hw_irq_handler_t h, void *arg, unsigned int p) { (void)arg; (void)p; on_mid = h; return 0; }
void l1hw_tpu_irq_enable(bool on) { (void)on; }
void l1hw_tpu_mid_irq_enable(bool on) { (void)on; }
void l1hw_tpu_init(uint32_t n) { (void)n; }
void l1hw_tpu_start(void) {}
void l1hw_tpu_mid_irq_tick(uint32_t tick) { (void)tick; }
uint16_t l1hw_tpu_counter(void) { return 50; }
void l1hw_tpu_ramp(const uint16_t up[L1HW_TPU_RAMP_STEPS], const uint16_t down[L1HW_TPU_RAMP_STEPS]) { (void)up; (void)down; }
void l1hw_tpu_frame_ticks(uint32_t n) {
	assert(n > l1hw_tpu_counter() && n < 2 * FRAME + FRAME);
	air.length = n;
}
static void publish(void) {
	next = made;
	made = (struct window){0};
}
void l1hw_tpu_publish(unsigned int bank, const struct l1hw_tpu_event *e, size_t n, uint32_t groups) { (void)bank; (void)e; (void)n; (void)groups; publish(); }
void l1_publish(unsigned int bank, const struct l1_win *w) { (void)bank; (void)w; publish(); }
void l1_publish_idle(unsigned int bank) { (void)bank; made = (struct window){0}; publish(); }
void l1_publish_quiet(unsigned int bank) { (void)bank; made = (struct window){.rf_reset = true}; publish(); }
void l1_publish_rf_init(unsigned int bank, bool first) { (void)bank; (void)first; made = (struct window){.rf_init = true}; publish(); }
static uint16_t sync_arfcn;
void l1_publish_fcch(unsigned int bank, enum l1_fcch_step step) {
	(void)bank;
	made = (struct window){0};
	publish();
	if (step == L1_FCCH_START) {
		air.searching = true;
		air.from = air.start + air.length;
	}
}
void l1_publish_sch(unsigned int bank) { (void)bank; made = (struct window){.sch = true}; publish(); }
void l1_publish_scan(unsigned int bank) { (void)bank; publish(); }

static struct l1_win win;
struct l1_win *l1_win_begin(void) { made = (struct window){0}; return &win; }
void l1_win_frame(struct l1_win *w) { (void)w; }
void l1_win_close(struct l1_win *w) { (void)w; }
void l1_win_monitor(struct l1_win *w) { (void)w; }
void l1_win_neighbour(struct l1_win *w, unsigned int k) { (void)w; (void)k; }
void l1_win_rx(struct l1_win *w) { (void)w; made.rx = true; }
static uint16_t tx_slot, rx_slot;
static uint8_t ramp_pcl;
void l1_win_tx(struct l1_win *w, bool high, unsigned int ta, bool normal) {
	(void)w;
	(void)high;
	made.tx = normal ? NORMAL : ACCESS;
	made.ta = (uint8_t)ta;
	made.pcl = ramp_pcl;
	made.tx_arfcn = tx_slot;
}
int l1_txpwr_ramp(const struct l1_txpwr_cal *c, uint8_t band, uint8_t pcl, const struct l1_txpwr_cond *cond, struct l1_txpwr_ramp *out) {
	(void)c; (void)band; (void)cond;
	memset(out, 0, sizeof(*out));
	ramp_pcl = pcl;
	return 0;
}
void l1_slots_receive(unsigned int bank, struct gsm_l1_channel c, uint16_t s) { (void)bank; (void)s; rx_slot = c.arfcn; made.rx_arfcn = rx_slot; }
void l1_slots_transmit(unsigned int bank, struct gsm_l1_channel c) { (void)bank; tx_slot = c.arfcn; }
uint16_t l1_slots_receive_sync(unsigned int bank, struct gsm_l1_channel c) { (void)bank; sync_arfcn = c.arfcn; return 0; }
void l1_slots_rf_init(unsigned int bank) { (void)bank; }
void l1_slots_monitor_at(unsigned int bank, struct gsm_l1_channel c, uint16_t s) { (void)bank; (void)c; (void)s; }
uint16_t l1_slots_monitor(unsigned int bank, struct gsm_l1_channel c) { (void)bank; (void)c; return 0; }
uint16_t l1_slots_neighbour(unsigned int bank, unsigned int k, struct gsm_l1_channel c) { (void)bank; (void)k; (void)c; return 0; }

/* ---- the DSP ---- */

static const struct cell *tuned(uint16_t arfcn) {
	const struct cell *c = arfcn == a.arfcn ? &a : arfcn == b.arfcn ? &b : NULL;

	return c && c->on ? c : NULL;
}

bool l1_dsp_pending(void) { return air.pending != 0; }
int l1_dsp_reply(void) { return 0; }
int l1_dsp_send(uint16_t id, const uint16_t *p, size_t n) {
	(void)p; (void)n;
	if (air.pending)
		return -EBUSY;
	if (id == L1_CMD_BB_OFF)
		air.bb_off++;
	if (id == L1_CMD_IDLE)
		air.idle++;
	if (id != L1_CMD_DTX_ON)
		air.tch = false;
	air.pending = 1;
	return 0;
}
void l1_dsp_fcch_arm(void) { air.searching = false; }
/* The start is of the burst's end of the tail bits: 550 ticks before the frame here, as the
 * equaliser's reference of the SCH is 0x256 after the window's. */
bool l1_dsp_fcch_done(uint16_t out[5]) {
	const struct cell *c = tuned(sync_arfcn);

	if (!air.searching || !c)
		return false;
	for (int64_t fn = (air.from - c->zero) / FRAME; c->zero + fn * FRAME + TS <= air.start; fn++) {
		int64_t at = c->zero + fn * FRAME;

		if (at - 550 < air.from || fn % 51 % 10 != 0 || fn % 51 == 50)
			continue;
		out[0] = 2;
		out[1] = (uint16_t)((at - 550 - air.from) / 8);
		out[2] = 0x90;
		out[4] = 100;
		return true;
	}
	return false;
}
void l1_dsp_sch_arm(void) {}
bool l1_dsp_sch_busy(void) { return false; }
static uint32_t sch_data(uint8_t bsic, uint32_t fn) {
	uint32_t t1 = fn / 1326u, t2 = fn % 26u, t3p = (fn % 51u - 1u) / 10u;

	return (uint32_t)bsic << 2 | (t1 & 1u) << 23 | (t1 >> 1 & 0xFFu) << 8 | t1 >> 9 | t2 << 18 | (t3p & 1u) << 24 | (t3p >> 1) << 16;
}
static int16_t sch_position(uint32_t *data) {
	const struct cell *c = tuned(sync_arfcn);

	if (!c)
		return 0x256;
	int64_t fn = (air.sch_start + 2000 - c->zero) / FRAME, at = c->zero + fn * FRAME - air.sch_start;

	if (fn % 51 % 10 != 1 || at < 0)
		return 0x256;
	if (data)
		*data = sch_data(c->bsic, (uint32_t)(fn % GSM_L1_HYPERFRAME));
	return (int16_t)at;
}
bool l1_dsp_sch_done(uint16_t out[4], int16_t *position) {
	uint32_t data = 0;

	*position = sch_position(&data);
	out[0] = 0;
	out[1] = data == 0;
	out[2] = (uint16_t)data;
	out[3] = (uint16_t)(data >> 16);
	return true;
}
static uint16_t shared[0x600];
uint16_t l1hw_dsp_shared_get(unsigned int word) {
	return word == L1_W_SCH_POSITION ? (uint16_t)sch_position(NULL) : shared[word];
}
void l1hw_dsp_shared_set(unsigned int word, uint16_t v) { (void)word; (void)v; }
void l1hw_dsp_shared_fill(unsigned int word, uint16_t v, size_t n) { (void)word; (void)v; (void)n; }
void l1hw_dsp_flags_set(uint16_t f) { (void)f; }
void l1hw_dsp_flags_clear(uint16_t f) { (void)f; }
static unsigned rearm;
static uint8_t armed_band;
void l1_dsp_rearm_modulator(unsigned int band) { rearm = 8; armed_band = (uint8_t)band; }
void l1_dsp_modulator_band(unsigned int band) { (void)band; }
bool l1_dsp_setup_poll(void) { return rearm == 0 || --rearm == 0; }
static unsigned received[5];
int l1_dsp_cch_rx(unsigned int tsc, enum l1_blk_class cls, uint32_t fn) {
	if (air.pending)
		return -EBUSY;
	assert(channel.cell && !channel.tch && tsc == (cls == L1_BLK_BCCH ? channel.cell->bsic & 7u : 3u));
	assert(fn == frame_of(channel.cell, air.start + air.length, 0));
	received[cls]++;
	return 0;
}
int l1_dsp_cch_tx(unsigned int tsc, uint32_t fn) {
	assert(tsc == 3 && fn == frame_of(channel.cell, air.start, 0) + 1u);
	sent.blocks++;
	return 0;
}
int l1_dsp_tch26(unsigned int tn, unsigned int tsc, uint32_t fn, uint8_t type, uint8_t sub) {
	if (air.pending)
		return -EBUSY;
	assert(channel.tch && tn == channel.tn && tsc == 3 && type == 1 && sub == 0);
	/* Sent on timeslot 0 of the frame before. */
	assert(fn == frame_of(channel.cell, air.start, 0) + 1u);
	air.tch = true;
	air.pending = 1;
	return 0;
}
bool l1_dsp_dl_early(unsigned int bursts) { (void)bursts; return false; }
bool l1_dsp_dl_block(uint8_t d[GSM_L1_BLOCK_BYTES], unsigned int *status, uint8_t *errors) {
	memset(d, 0, GSM_L1_BLOCK_BYTES);
	*status = 0;
	*errors = 0;
	d[0] = channel.pcl;
	d[1] = channel.ta;
	return true;
}
int l1_dsp_tch_dl(uint8_t d[GSM_L1_BLOCK_BYTES], bool facch, uint16_t *errors) { (void)d; (void)facch; *errors = 0; return 0; }
void l1_dsp_tch_facch_go(void) { sent.blocks++; }
void l1_dsp_tch_ul(const uint8_t d[GSM_L1_BLOCK_BYTES], unsigned base) { (void)d; (void)base; }
void l1_dsp_ul_block(const uint8_t d[GSM_L1_BLOCK_BYTES]) { (void)d; }
void l1_dsp_rach_words(uint8_t ra, uint8_t bsic) {
	assert(!air.access_words);
	air.access_words = true;
	air.reference = ra;
	air.rach_bsic = bsic;
}
void l1_dsp_frame_ack(void) {}
void l1_dsp_mon_index(unsigned int i) { (void)i; }
int16_t l1_dsp_mon_level(unsigned int m) { (void)m; return L1_LEVEL_NONE; }
int16_t l1_dsp_camp_level(unsigned int r) { (void)r; return L1_LEVEL_NONE; }
void l1_cipher_key(uint8_t algo, const uint8_t key[GSM_L1_KEY_BYTES], uint8_t len) { (void)algo; (void)key; (void)len; }
bool l1_cipher_poll(void) { return true; }
void l1hw_dsp_xram_claim(void) {}
void l1hw_dsp_xram_release(void) {}
bool l1hw_dsp_idle_ok(void) { return true; }

/* ---- the rest ---- */

static uint16_t afc_written;
static char afc_state;
void l1hw_afc_set(uint16_t v, bool on) { assert(on); afc_written = v; }
void l1hw_afc_init(void) {}
uint16_t l1_agc_scanned(struct gsm_l1_channel c, uint16_t used, int16_t level, bool early) { (void)c; (void)used; (void)level; (void)early; return L1_SCAN_NONE; }
uint8_t l1_agc_scan_rxlev(uint16_t mean) { (void)mean; return 0; }
void l1_afc_radio_start(void) {}
void l1_afc_update(void) {}
uint16_t l1_afc_start(void) { return 0x4800; }
void l1_afc_search_start(uint8_t band) { (void)band; }
uint16_t l1_afc_handover_start(uint8_t band) { (void)band; afc_state = 'n'; return 0x8000 | 0x4D10; }
uint16_t l1_afc_handover_return(void) { afc_state = 'o'; return 0x8000 | 0x4D20; }
uint16_t l1_afc_sync(int16_t f) { (void)f; return 0; }
void l1_afc_camp_start(uint8_t band, uint8_t n) { (void)band; (void)n; }
uint16_t l1_afc_camp_frame(uint8_t s, uint8_t band, uint8_t n, bool due) { (void)s; (void)band; (void)n; (void)due; return 0; }
bool l1_afc_burst(enum l1_sync_use u, uint16_t f, uint16_t q, uint16_t k) { (void)u; (void)f; (void)q; (void)k; return true; }
bool l1_afc_word_fresh(uint16_t f, uint16_t l) { (void)f; (void)l; return false; }
uint16_t l1_afc_word_taken(uint16_t w) { return w; }
void l1_afc_tx_level(uint8_t pcl) { (void)pcl; }
void l1_afc_serving_level(uint16_t e) { (void)e; }
bool l1_afc_level_varies(void) { return false; }
void l1_afc_slept(uint32_t n) { (void)n; }
void l1_subrange_start(void) {}
void l1_subrange_camp(bool on) { (void)on; }
void l1_agc_load(void) {}
void l1_find_blocks(const uint16_t *ids, unsigned int n, struct l1_agc_src *src, uint8_t (*copy)[16]) { (void)ids; (void)copy; memset(src, 0, n * sizeof(*src)); }
int l1hw_rf_board_init(void) { return 0; }
void l1hw_rf_board_stop(void) {}
bool l1hw_rf_board_power(bool on) { if (!on) air.initialised = false; return true; }
void l1hw_rf_am_loop(const uint16_t p[L1HW_RF_AM_LOOP_PAIRS][2]) { (void)p; }
bool l1hw_antenna_detect(void) { return false; }
bool l1hw_tx_second_set(void) { return false; }
struct l1hw_rf_channel l1hw_rf_channel(unsigned int i) { (void)i; return (struct l1hw_rf_channel){0}; }
unsigned int l1hw_rf_index(uint8_t band, uint16_t arfcn) { (void)band; return arfcn; }
int16_t l1hw_rf_level_ref(void) { return 0; }
void l1hw_sleep_client(uint32_t (*f)(void), void (*s)(uint32_t)) { (void)f; (void)s; }
void l1hw_cpu_request(enum l1hw_cpu_client c, enum l1hw_cpu_level l) { (void)c; (void)l; }
void siegsm_sem_post(siegsm_sem_t *s) { (void)s; }
volatile bool l1_tx_allowed = true;
void l1_pdch_reset(void) { l1.pdch_tn = GSM_L1_PDCH_NONE; }
void l1_pdch_apply(const struct gsm_l1_msg *m) { (void)m; assert(0); }
bool l1_pdch_busy(void) { return false; }
bool l1_pdch_moved(void) { return false; }
void l1_pdch_window(unsigned int bank) { (void)bank; }
void l1_pdch_frame_start(void) {}
void l1_pdch_frame_any(void) {}

/* ---- the upper layers ---- */

static struct gsm_l1_msg reqs[17], inds[65];
static struct gsm_l1_msg got[GSM_L1_HANDOVER_SENT + 1];
static unsigned events[GSM_L1_HANDOVER_SENT + 1];

static void frame(void) {
	air.start += air.length;
	air.length = FRAME;
	run = next;
	if (run.rf_reset)
		air.initialised = false;
	if (run.rf_init)
		air.initialised = true;
	if (run.sch)
		air.sch_start = air.start;
	if (run.tx != NOTHING)
		burst();
	bool pending = air.pending;
	on_frame(0, NULL);
	if (pending)
		air.pending = 0;
	if (next.sch)
		next.sch = true;
	on_mid(0, NULL);
	struct gsm_l1_msg m;

	while (l1_ring_get(&l1.ind, &m)) {
		assert(m.type != GSM_L1_FBSB_CONF || m.fbsb_conf.result == 0);
		assert(m.type != GSM_L1_DATA_IND || m.data_ind.cell.arfcn == channel.cell->arfcn);
		if (m.type != GSM_L1_HANDOVER_IND)
			continue;
		got[m.handover_ind.event] = m;
		events[m.handover_ind.event]++;
	}
}

static void frames(unsigned int n) {
	while (n--)
		frame();
}

static void put(struct gsm_l1_msg m) {
	assert(l1_ring_put(&l1.req, &m));
}

static void step(enum gsm_l1_handover_step s, uint16_t arfcn, uint8_t bsic, uint8_t value, bool until) {
	put((struct gsm_l1_msg){.type = GSM_L1_HANDOVER_REQ, .handover = {.step = s, .cell.arfcn = arfcn,
	        .bsic = bsic, .timeout_frames = 867, .reference = value, .timing_advance = value,
	        .until_advance = until}});
}

static void forget(void) {
	memset(&sent, 0, sizeof(sent));
	memset(events, 0, sizeof(events));
	memset(received, 0, sizeof(received));
}

/* SDCCH/8 sub on timeslot 0, or a TCH/F. */
static void establish(const struct cell *c, bool tch, uint8_t tn, uint8_t sub, uint8_t ta, uint8_t pcl) {
	channel.cell = c;
	channel.tch = tch;
	channel.tn = tn;
	channel.sub = sub;
	channel.ta = ta;
	channel.pcl = pcl;
	put((struct gsm_l1_msg){.type = GSM_L1_PARAM_REQ, .param = {.timing_advance = ta, .tx_power = pcl}});
	struct gsm_l1_msg m = {.type = GSM_L1_DM_EST_REQ, .dm_est = {.assignment = {.fixed = true, .carrier.arfcn = c->arfcn}, .tsc = 3, .tch_mode = 1}};

	m.dm_est.chan_nr = tch ? GSM_L1_CHAN_TCHF | tn : GSM_L1_CHAN_SDCCH8(sub);
	put(m);
}

static void data(void) {
	put((struct gsm_l1_msg){.type = GSM_L1_DATA_REQ, .data_req = {.chan_nr = l1.dm_chan_nr}});
}

static void phone_on(void) {
	memset(&l1, 0, sizeof(l1));
	memset(&next, 0, sizeof(next));
	memset(&air, 0, sizeof(air));
	forget();
	channel.cell = NULL;
	a.on = b.on = true;
	air.length = FRAME;
	air.start = 1234567890123;
	l1.req = (struct l1_ring){.slot = reqs, .size = 17};
	l1.ind = (struct l1_ring){.slot = inds, .size = 65};
	assert(l1_sched_start() == 0);
	frames(8);
	assert(l1.mode == L1_MODE_IDLE);
	put((struct gsm_l1_msg){.type = GSM_L1_FBSB_REQ, .fbsb_req = {.cell.arfcn = a.arfcn, .ccch_mode = GSM_L1_CCCH_NONE}});
	channel.cell = &a;
	for (unsigned int i = 0; l1.mode != L1_MODE_CAMP || i < 8; i++) {
		assert(i < 100);
		frame();
	}
	frames(2);
	assert(l1.bsic == a.bsic && l1.fn == frame_of(&a, air.start, 0));
}

/* The two cells' clocks: b's frames start `ticks` after a's, numbered `ahead` on. */
static void cells(uint32_t ticks, uint32_t ahead) {
	a.zero = 1234567890123 - 700001 * (int64_t)FRAME - 4321;
	b.zero = a.zero + ticks - (int64_t)ahead * FRAME;
}

static void on_channel(bool tch, uint8_t tn, uint8_t sub) {
	phone_on();
	establish(&a, tch, tn, sub, 5, 9);
	frames(40);
	l1.pwrc = l1.dtx_full = true; /* as the cell's SI6 gave them */
	l1.dtx_on = true;
	data();
	frames(110);
	assert(sent.normal && !sent.access && sent.ta == 5 && sent.pcl == 9 && sent.blocks);
}

/* To the end of the search: nothing goes out from the channel's end on. */
static void search(uint8_t bsic) {
	step(GSM_L1_HANDOVER_SYNC, b.arfcn, bsic, 0, false);
	for (unsigned int i = 0; l1.ho.phase != L1_HO_SYNC; i++) {
		assert(i <= 31);
		frame();
	}
	forget();
	channel.cell = NULL;
	for (unsigned int i = 0; !events[GSM_L1_HANDOVER_FOUND] && !events[GSM_L1_HANDOVER_FAILED]; i++) {
		assert(i < 870);
		frame();
	}
	assert(!sent.normal && !sent.access);
}

/* Back on the old channel: the bursts are on its frames again, as burst() checks. */
static void check_return(bool tch, uint8_t tn, uint8_t sub) {
	struct channel left = channel;
	unsigned int accesses = sent.access;

	step(GSM_L1_HANDOVER_RETURN, 0, 0, 0, false);
	establish(&a, tch, tn, sub, 5, 9);
	/* The channel left may take until its next block to stop, but is silent at once. */
	struct channel back = channel;

	channel = left;
	for (unsigned int i = 0; l1.ho.phase != L1_HO_OFF || i == 0; i++) {
		assert(i <= 32);
		unsigned int normal = sent.normal;

		frame();
		assert(i < 1 || (sent.normal == normal && sent.access <= accesses + 1));
	}
	channel = back;
	assert(afc_written == 0x4D20 && afc_state == 'o');
	frames(40);
	assert(l1.dm && l1.cell.arfcn == a.arfcn && l1.bsic == a.bsic && l1.tsc == (a.bsic & 7u));
	assert(l1.fn == frame_of(&a, air.start, tch ? tn : 0));
	assert(l1.pwrc && l1.dtx_full && armed_band == GSM_L1_BAND_GSM900);
	forget();
	data();
	frames(110);
	assert(sent.normal && !sent.access && sent.ta == 5 && sent.pcl == 9 && sent.blocks);
	assert(tch || (received[L1_BLK_DED] && received[L1_BLK_SACCH]));
}

/* Waits for the first access burst and checks that nothing else goes out before `after` more. */
static void accesses(unsigned int after) {
	for (unsigned int i = 0; !sent.access; i++) {
		assert(i < 90);
		frame();
	}
	assert(events[GSM_L1_HANDOVER_STARTED] == 1);
	data();
	frames(after);
	assert(!sent.normal && !sent.blocks);
}

static void check_found(uint32_t ticks, uint32_t ahead) {
	const struct gsm_l1_msg *m = &got[GSM_L1_HANDOVER_FOUND];

	assert(events[GSM_L1_HANDOVER_FOUND] == 1 && !events[GSM_L1_HANDOVER_FAILED]);
	assert(m->handover_ind.ticks == ticks && m->handover_ind.frames == ahead % GSM_L1_HYPERFRAME);
	assert(l1.cell.arfcn == b.arfcn && l1.bsic == b.bsic && l1.tsc == (b.bsic & 7u));
	assert(afc_state == 'n');
	/* Without a channel nothing is received, so that nothing of this cell passes for the old one's. */
	frames(60);
	assert(!received[L1_BLK_BCCH] && !received[L1_BLK_PCH] && !sent.normal && !sent.access);
}

/* The cells' phase stays as it is, so a search that fails at one fails there every time. */
static void check_every_phase(void) {
	for (uint32_t ticks = 0; ticks < FRAME; ticks += 37) {
		cells(ticks, ticks * 13);
		on_channel(false, 0, ticks % 8);
		search(b.bsic);
		check_found(ticks, ticks * 13);
	}
}

/* A handover that isn't synchronised: access bursts until the network's timing advance. */
static void check_physical_information(bool from_tch, bool to_tch, uint8_t tn, uint32_t ticks, uint32_t ahead) {
	cells(ticks, ahead);
	on_channel(from_tch, 3, 2);
	search(b.bsic);
	check_found(ticks, ahead);
	step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, true);
	establish(&b, to_tch, tn, 5, 0, 11);
	accesses(to_tch ? 52 : 102);
	assert(sent.access >= (to_tch ? 46u : 8u) && sent.pcl == 11);
	assert(!events[GSM_L1_HANDOVER_SENT]);
	step(GSM_L1_HANDOVER_ADVANCE, 0, 0, 17, false);
	channel.ta = 17;
	frame();
	frame();
	forget();
	data();
	frames(110);
	assert(!sent.access && sent.normal && sent.blocks && sent.ta == 17);
	step(GSM_L1_HANDOVER_KEEP, 0, 0, 0, false);
	step(GSM_L1_HANDOVER_RETURN, 0, 0, 0, false); /* too late */
	frames(110);
	assert(l1.dm && l1.cell.arfcn == b.arfcn && l1.ho.phase == L1_HO_OFF);
}

/* A synchronised one: four bursts, then the channel with the advance worked out. */
static void check_synchronised(bool to_tch, uint8_t tn) {
	cells(7777, 1234);
	on_channel(true, 3, 0);
	search(b.bsic);
	check_found(7777, 1234);
	step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, false);
	establish(&b, to_tch, tn, 3, 21, 11);
	for (unsigned int i = 0; !events[GSM_L1_HANDOVER_SENT]; i++) {
		assert(i < 90 && !sent.normal && !sent.blocks);
		frame();
	}
	data();
	frames(110);
	assert(sent.access == 4 && sent.normal && sent.blocks && sent.ta == 21);

	/* The access may be left out. */
	on_channel(false, 0, 1);
	search(b.bsic);
	establish(&b, to_tch, tn, 3, 21, 11);
	frames(30);
	data();
	frames(110);
	assert(!sent.access && sent.normal && sent.blocks && sent.ta == 21);
}

static void check_ways_back(void) {
	static const struct { bool tch; uint8_t tn, sub; } from[] = {{true, 0, 0}, {true, 6, 0}, {false, 0, 0}, {false, 0, 7}};

	for (unsigned int i = 0; i < 4; i++) {
		bool tch = from[i].tch;
		uint8_t tn = from[i].tn, sub = from[i].sub;

		for (uint32_t ticks = 0; ticks < FRAME; ticks += 1111) {
			cells(ticks, 100000 + ticks);
			/* In the middle of the search. */
			for (unsigned int n = 0; n < 30; n += 3) {
				on_channel(tch, tn, sub);
				step(GSM_L1_HANDOVER_SYNC, b.arfcn, b.bsic, 0, false);
				while (l1.ho.phase != L1_HO_SYNC)
					frame();
				channel.cell = NULL;
				frames(n);
				check_return(tch, tn, sub);
			}
			/* Right after it, and some time later. */
			on_channel(tch, tn, sub);
			search(b.bsic);
			frames(ticks % 13);
			check_return(tch, tn, sub);
			/* From the new channel, during its access and long after. */
			for (unsigned int n = 0; n < 4; n++) {
				bool to_tch = n & 1u;

				on_channel(tch, tn, sub);
				search(b.bsic);
				step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, true);
				establish(&b, to_tch, 4, 6, 0, 11);
				if (n < 2)
					frames(3 + ticks % 7);
				else
					accesses(70);
				check_return(tch, tn, sub);
			}
			/* And from a channel that was up, whose link failed. */
			on_channel(tch, tn, sub);
			search(b.bsic);
			establish(&b, true, 1, 0, 3, 11);
			frames(200);
			check_return(tch, tn, sub);
		}
	}
}

static void check_not_found(void) {
	cells(3000, 77);
	for (unsigned int i = 0; i < 2; i++) {
		on_channel(true, 2, 0);
		b.on = i == 1;
		/* No carrier, then another cell on it. */
		search(i ? b.bsic ^ 8u : b.bsic);
		assert(events[GSM_L1_HANDOVER_FAILED] == 1 && !events[GSM_L1_HANDOVER_FOUND]);
		/* Long enough for the receiver to be switched off. */
		frames(300);
		assert(!sent.normal && !sent.access);
		check_return(true, 2, 0);
	}
}

/* No answer and nobody who ends it: the bursts stop after a second. */
static void check_access_ends(void) {
	cells(5, 5);
	on_channel(true, 2, 0);
	search(b.bsic);
	step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, true);
	establish(&b, true, 7, 0, 0, 11);
	accesses(400);
	assert(sent.access == 217);
	unsigned int last = sent.access;

	frames(500);
	assert(sent.access == last && !sent.normal);
	check_return(true, 2, 0);
}

/* A release, a reset and a search in the middle of it end the handover. */
static void check_ends(void) {
	cells(1250, 9);
	for (unsigned int i = 0; i < 3; i++) {
		on_channel(true, 5, 0);
		search(b.bsic);
		step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, true);
		establish(&b, true, 1, 0, 0, 11);
		accesses(20);
		if (i == 0)
			put((struct gsm_l1_msg){.type = GSM_L1_DM_REL_REQ});
		else if (i == 1)
			put((struct gsm_l1_msg){.type = GSM_L1_RESET_REQ});
		else
			put((struct gsm_l1_msg){.type = GSM_L1_FBSB_REQ, .fbsb_req = {.cell.arfcn = a.arfcn}});
		for (unsigned int n = 0; n < 33; n++) {
			if (!l1.dm)
				channel.tch = false;
			if (i == 2 && !l1.dm)
				channel.cell = &a;
			frame();
		}
		forget();
		assert(l1.ho.phase == L1_HO_OFF && !l1.ho.access && !l1.dm);
		frames(100);
		assert(!sent.normal && !sent.access);
		assert(l1.mode == (i == 1 ? L1_MODE_IDLE : L1_MODE_CAMP));
	}
	/* Without a channel there is nothing to hand over. */
	phone_on();
	step(GSM_L1_HANDOVER_SYNC, b.arfcn, b.bsic, 0, false);
	frames(2);
	assert(events[GSM_L1_HANDOVER_FAILED] == 1 && l1.mode == L1_MODE_CAMP);
	step(GSM_L1_HANDOVER_RETURN, 0, 0, 0, false);
	step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, true);
	step(GSM_L1_HANDOVER_ADVANCE, 0, 0, 9, true);
	frames(2);
	assert(l1.ho.phase == L1_HO_OFF && !l1.ho.access && l1.mode == L1_MODE_CAMP);
}

int main(void) {
	check_every_phase();
	for (unsigned int tn = 0; tn < 8; tn++)
		check_physical_information(tn & 1u, true, (uint8_t)tn, 1249 * tn, 40000 * tn + 3);
	check_physical_information(true, false, 0, 9999, GSM_L1_HYPERFRAME - 1);
	check_physical_information(false, false, 0, 4, 2);
	check_synchronised(true, 6);
	check_synchronised(false, 0);
	check_not_found();
	check_access_ends();
	check_ends();
	check_ways_back();
	return 0;
}
