/* SPDX-License-Identifier: MIT */
/*
 * The AFC start value (l1_afc.h): the phone's blocks read once, the value worked out from a fresh
 * VCXO temperature at the layer's start and for every cell search (thread), written by the frame
 * interrupt when the search starts. The stock reads the same sensor for the board and the VCXO
 * (gsm-l1-rf.md fact 30), so the reading is l1hw_temperature_dk()'s.
 */
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_afc.h"
#include "l1_internal.h"
#include "l1_timing.h"

static struct l1_afc_cal cal;
static enum l1_afc_status cal_status = L1_AFC_NOT_READ;
static bool loaded;
static uint8_t model_buf[L1_AFC_MODEL_SIZE], state_buf[L1_AFC_STATE_SIZE];

static volatile uint16_t start = L1_AFC_DEFAULT;
static volatile uint16_t curve_value = L1_AFC_DEFAULT; /* the curve's, also in the fixed modes */
static volatile uint8_t status = L1_AFC_NOT_READ;
static volatile int16_t temp_dc;
static volatile bool have_temp;
static volatile int32_t correction;
static volatile int32_t trial; /* gsm_l1_afc_trial(): added to the correction, for a hardware test */
static volatile int32_t base_f;  /* the correction the start value came from, the sub-range's included */

/* The loop (l1_afc_track.c), run by the frame interrupts: from a search's start on, and while
 * camped: idle, an access, a dedicated, a traffic or the packet channel. */
static struct l1_afc_track trk;
static uint32_t trk_frames; /* since the camp's last update */
static volatile uint32_t trk_updates, trk_large;
static volatile int32_t trk_base; /* the correction the search started from */

/* The stock's start value (l1_afc.h, gsm-l1-rf.md fact 47), without the hardware test's trial
 * offset, which is added when a search starts from it. */
static struct l1_afc_start start_v;
static bool start_set;
static volatile uint16_t trk_afc; /* the AFCVAL with its output enable the loop wrote last, or 0 */

#define TRACK_SEARCH_K 52 /* the search's interval word (the stock's R+6 for state 0x0B) */
#define TRACK_IDLE_LEAD 3 /* the update's frames into the paging block (fact 47) */
#define TRACK_CHANNEL_K 51 /* states 0x0E and 0x10: an update every 51 frames (fact 46) */
#define TRACK_TRAFFIC_K 52 /* 0x0F and 0x11 (fact 55) */
#define TRACK_LARGE    150 /* a measurement this far off (Hz) counts as a large move */

/* The stock's learning (l1_afc_learn.c, gsm-l1-rf.md facts 48-49): run by the frame interrupts,
 * its model input refreshed by the thread; a sample's sums are written into EEFULL 5439 +0x34 by
 * the thread (l1_afc_learn_save_now(), from gsm_l1_work()), D132's checks around the write. */
static struct l1_afc_learn lrn;
static bool lrn_ready;
static uint8_t lrn_saved[L1_AFC_LEARN_LEN];   /* 5439 +0x34 as loaded or last written */
/* gsm_l1_afc_learn(): a sample at the next idle update */
static volatile bool lrn_take;
static uint8_t lrn_pending[L1_AFC_LEARN_LEN];
static volatile bool lrn_dirty;
static uint32_t lrn_saves;
static int32_t lrn_save_err;
static uint16_t lrn_level; /* the serving cell's first level since the last update */
static bool lrn_have_level;

/* The Bright 6PLA's sub-range (l1_afc.h): read at the first radio start that has the chip, then
 * kept across radio starts; a move is saved into EEFULL 5436 +0x12 as the stock saves it (from
 * gsm_l1_work(), a thread), so the phone's next start takes it too. */
static struct l1_subrange_cal sub_cal;
static uint8_t sub_status = L1_SUBRANGE_OFF;
static bool sub_loaded;
static uint8_t sub_buf[L1_SUBRANGE_RANGE_SIZE];
static volatile uint16_t sub_applied; /* R7's since this radio start */
static volatile uint16_t sub_next;    /* for the next radio start */
static volatile uint32_t sub_moves;
static struct l1_subrange_track track;
static uint16_t sub_saved;  /* 5436 +0x12 as last read or written */
static uint16_t sub_failed; /* the value whose write failed: not tried again */
static bool sub_has_failed;
static uint32_t sub_saves;
static int32_t sub_save_err;

static int read_full(uint32_t id, uint8_t *buf, uint32_t max, struct l1_afc_src *src) {
	uint32_t len;
	uint8_t version;
	int ret = l1hw_cal_eefull(id, buf, max, &len, &version);

	*src = (struct l1_afc_src){0};
	if (ret == 0)
		*src = (struct l1_afc_src){buf, len, version, true};
	return ret;
}

static struct l1_afc_src curve;

static void load(void) {
	struct l1_afc_src model, state;
	struct l1hw_cal_block e;

	int model_ret = read_full(L1_AFC_MODEL_ID, model_buf, sizeof(model_buf), &model);
	int state_ret = read_full(L1_AFC_STATE_ID, state_buf, sizeof(state_buf), &state);
	int ret = l1hw_cal_eelite(L1_AFC_CURVE_ID, &e);

	/* The curve is 0xDC bytes, never one the index holds inline (a copy that would go away). */
	curve = (struct l1_afc_src){0};
	if (ret == 0 && e.data != e.inline_data)
		curve = (struct l1_afc_src){e.data, e.size, e.version, true};
	cal_status = l1_afc_parse(&model, &state, &curve, &cal);
	if (cal_status == L1_AFC_OK && model.size == L1_AFC_MODEL_SIZE) {
		l1_afc_learn_init(&lrn, cal.ref_dc, model_buf, model.size);
		memcpy(lrn_saved, model_buf + L1_AFC_LEARN_AT, L1_AFC_LEARN_LEN);
		lrn_ready = true;
	}
	loaded = model_ret != -EAGAIN && state_ret != -EAGAIN && ret != -EAGAIN;
}

/* Thread: the model evaluated again, for the learning and the drift predictor's slope (the
 * stock's monitor, A0B213BC). */
static void learn_model(int16_t dc, int32_t f) {
	siegsm_irqstate_t st = siegsm_irq_save();

	trk.slope = l1_afc_slope(&cal, dc);
	if (lrn_ready)
		l1_afc_learn_model(&lrn, dc, f);
	siegsm_irq_restore(st);
}

/* The uplink's power control level as it is stepped (the stock's A8F1D6C6 for one slot). */
void l1_afc_tx_level(uint8_t pcl) {
	trk.pcl = pcl;
}

void l1_afc_temperature(int err, int dk) {
	if (err == 0 && loaded && cal_status == L1_AFC_OK)
		learn_model((int16_t)(dk - 2730), l1_afc_model(&cal, (int16_t)(dk - 2730)));
}

/* Frame interrupts: a state entry, for the learning and the receive gain's level variability. */
static void learn_enter(uint8_t state) {
	if (!lrn_ready)
		return;
	l1_afc_learn_enter(&lrn, state);
	l1_afc_learn_agc_enter(&lrn);
	lrn_have_level = false;
}

void l1_afc_serving_level(uint16_t eighths) {
	if (!lrn_have_level) {
		lrn_level = eighths;
		lrn_have_level = true;
	}
}

void l1_afc_update(void) {
	int dk = 0;
	uint16_t value = L1_AFC_DEFAULT;

	if (!loaded)
		load();
	int err = l1hw_temperature_dk(&dk);
	if (err == 0)
		temp_dc = (int16_t)(dk - 2730);
	if (cal_status != L1_AFC_OK) {
		status = cal_status;
	} else if (err < 0) {
		status = L1_AFC_NO_TEMP;
	} else {
		correction = l1_afc_model(&cal, temp_dc);
		learn_model(temp_dc, correction);
		int32_t f = correction + trial;

		if (sub_status == L1_SUBRANGE_OK)
			f += l1_subrange_offset(&sub_cal, sub_applied);
		base_f = f;
		if (!start_set) {
			l1_afc_start_init(&start_v, f - trial);
			start_set = true;
		}
		f = start_v.f + trial;
		value = l1_afc_value(&cal, f);
		curve_value = l1_afc_curve(&cal, f);
		status = L1_AFC_OK;
	}
	if (err == 0)
		have_temp = true;
	start = value;
}

static uint16_t apply(int32_t f) {
	curve_value = l1_afc_curve(&cal, f);
	trk_afc = (uint16_t)(l1_afc_value(&cal, f) | 0x8000u);
	return trk_afc;
}

static uint16_t track_apply(int32_t f) {
	(void)apply(f);
	trk_updates++;
	if (trk.x >= TRACK_LARGE || trk.x <= -TRACK_LARGE)
		trk_large++;
	return trk_afc;
}

/* At a radio start, before l1_afc_update(): the start value is the model's again (the stock's
 * afc_process_initialize, A0B21320). */
void l1_afc_radio_start(void) {
	start_set = false;
	if (trk.state == 0)
		trk.pcl = 0x20u; /* none yet (the stock's start-up value was not read) */
}

/* Frame interrupt, when a search starts, before its start value is written: the stock's
 * A0B21342 (gsm-l1-rf.md fact 47), then its state 0x0B on the cell's band from the start value
 * (facts 38, 43). */
void l1_afc_search_start(uint8_t band) {
	if (status == L1_AFC_OK)
		start = l1_afc_value(&cal, l1_afc_start_search(&start_v, base_f - trial) + trial);
	int32_t f = status == L1_AFC_OK ? start_v.f + trial : base_f;

	trk_base = f;
	trk_afc = 0;
	l1_afc_track_reset(&trk, f);
	l1_afc_track_enter(&trk, L1_AFC_TRACK_SEARCH, band, 0, false);
	learn_enter(L1_AFC_TRACK_SEARCH);
	if (status == L1_AFC_OK)
		curve_value = l1_afc_curve(&cal, f);
}


static struct l1_afc_track trk_left; /* the old cell's */

uint16_t l1_afc_handover_start(uint8_t band) {
	trk_left = trk;
	if (status != L1_AFC_OK)
		return 0;
	l1_afc_track_enter(&trk, L1_AFC_TRACK_SEARCH, band, 0, false);
	l1_afc_track_reset(&trk, trk.f);
	learn_enter(L1_AFC_TRACK_SEARCH);
	return track_apply(trk.f);
}

uint16_t l1_afc_handover_return(void) {
	trk = trk_left;
	trk_frames = 0;
	return status == L1_AFC_OK ? track_apply(trk.f) : 0;
}

/*
 * Frame interrupt: a found FCCH's frequency word (refused for being too far off, or accepted with
 * its SCH decoded), the stock's sync sample and update. The AFCVAL to write with the output
 * enable; 0 when the AFC isn't the model's (0x4800 stays).
 */
uint16_t l1_afc_sync(int16_t freq) {
	if (status != L1_AFC_OK || trk.state != L1_AFC_TRACK_SEARCH)
		return 0;
	l1_afc_track_sync(&trk, freq);
	uint16_t v = track_apply(l1_afc_track_update(&trk, TRACK_SEARCH_K, TRACK_SEARCH_K));

	if (lrn_ready)
		l1_afc_learn_after(&lrn, trk.f);
	return v;
}

static uint8_t paging_period(uint8_t n) {
	return n >= 2 && n <= 9 ? n : 2;
}

/* Mid-frame interrupt: the camp starts (state 0x0D), with the cell's paging period when known. */
void l1_afc_camp_start(uint8_t band, uint8_t n) {
	if (status != L1_AFC_OK)
		return;
	l1_afc_track_enter(&trk, L1_AFC_TRACK_IDLE, band, paging_period(n), false);
	learn_enter(L1_AFC_TRACK_IDLE);
	trk_frames = 0;
}

static bool camped(uint8_t state) {
	return state >= L1_AFC_TRACK_IDLE && state <= L1_AFC_TRACK_PACKET;
}

/* A received burst's fresh frequency word, its scaled quality and word 0x87. False when the state
 * has no use for it; one refused for its quality counts as taken, as in the stock. */
bool l1_afc_burst(enum l1_sync_use use, uint16_t freq, uint16_t quality, uint16_t kind) {
	if (status != L1_AFC_OK)
		return false;
	switch (use) {
	case L1_SYNC_IDLE:
		if (trk.state != L1_AFC_TRACK_IDLE)
			return false;
		l1_afc_track_burst(&trk, (int16_t)freq, quality);
		return true;
	case L1_SYNC_CHANNEL:
	case L1_SYNC_TRAFFIC:
		if (trk.state != L1_AFC_TRACK_ACCESS && trk.state != L1_AFC_TRACK_TRAFFIC &&
		    trk.state != L1_AFC_TRACK_DEDICATED)
			return false;
		if (use == L1_SYNC_CHANNEL)
			l1_afc_track_burst(&trk, (int16_t)freq, quality);
		else
			l1_afc_track_burst_if_good(&trk, (int16_t)freq, quality);
		return true;
	case L1_SYNC_PACKET:
		if (trk.state != L1_AFC_TRACK_PACKET)
			return false;
		l1_afc_track_packet(&trk, (int16_t)freq, quality, kind);
		return true;
	default:
		return false;
	}
}

/* Mid-frame interrupt, before an update (A0B211F0): the idle receive's level variability once a
 * paging period (FUN_a0b22dbe), then the learning with the update's mean word. */
static void learn_update(uint8_t state, uint32_t frames) {
	if (!lrn_ready)
		return;
	if (state == L1_AFC_TRACK_IDLE && lrn_have_level)
		l1_afc_learn_level(&lrn, lrn_level);
	lrn_have_level = false;
	int32_t x = l1_afc_track_mean(&trk);

	bool took = l1_afc_learn_update(&lrn, x, frames);

	if (!took && lrn_take && state == L1_AFC_TRACK_IDLE) {
		l1_afc_learn_take(&lrn);
		took = true;
	}
	if (took) {
		lrn_take = false;
		memcpy(lrn_pending, lrn.rec, L1_AFC_LEARN_LEN);
		lrn_dirty = true;
	}
}

int l1_afc_learn_request(void) {
	if (!lrn_ready)
		return -ENODEV;
	lrn_take = true;
	return 0;
}

void l1_afc_slept(uint32_t frames) {
	trk_frames += frames;
}

/*
 * Mid-frame interrupt, every frame while camped, before the frame's burst is read, with the state
 * and the cell's paging period as known now. A new state is entered at once (fact 40: into and out
 * of 0x0E-0x11 F moves by 0x33). The idle camp updates every 51 n frames, an access and an SDCCH
 * every 51, a traffic and the packet channel when due (fact 55). The AFCVAL to write, else 0.
 */
uint16_t l1_afc_camp_frame(uint8_t state, uint8_t band, uint8_t n, bool due) {
	uint16_t v = 0;
	int16_t k;

	if (status != L1_AFC_OK || !camped(trk.state))
		return 0;
	if (state != trk.state) {
		int32_t f = trk.f;

		l1_afc_track_enter(&trk, state, band, paging_period(n), false);
		learn_enter(state);
		trk_frames = 0;
		if (trk.f != f)
			v = track_apply(trk.f);
	}
	trk.n = paging_period(n);
	trk_frames++;
	if (state == L1_AFC_TRACK_TRAFFIC || state == L1_AFC_TRACK_PACKET) {
		k = TRACK_TRAFFIC_K;
	} else {
		k = state == L1_AFC_TRACK_IDLE ? (int16_t)(51 * trk.n) : TRACK_CHANNEL_K;
		due = trk_frames >= (uint32_t)k;
	}
	if (!due)
		return l1_afc_track_fast(&trk) ? apply(trk.f) : v;
	trk_frames = 0;
	learn_update(state, (uint32_t)k);
	l1_afc_start_learn(&start_v, state, trk.count, (uint16_t)(trk.hq + trk.other.count), trk.f - trial);
	/* The idle camp's K is the stock's frames to its next paging read from the update, 3 frames
	 * into the block (FUN_a0982f20: 99 of 102, gsm-l1-rf.md fact 47), over the nominal 51 n. */
	if (state == L1_AFC_TRACK_IDLE)
		v = track_apply(l1_afc_track_update(&trk, (int16_t)(k - TRACK_IDLE_LEAD), k));
	else
		v = track_apply(l1_afc_track_update(&trk, k, trk.k));
	if (lrn_ready)
		l1_afc_learn_after(&lrn, trk.f);
	l1_subrange_measured();
	return v;
}

/* Thread (gsm_l1_work()): a sample's sums written into EEFULL 5439 +0x34 as the stock's
 * FUN_a0b218ce writes them, with D132's checks; a failed write isn't tried again until the next
 * sample, and after a write that didn't read back every later one is refused. */
void l1_afc_learn_save_now(void) {
	static const struct l1_afc_learn_io io = {l1hw_cal_eefull, l1hw_cal_eefull_write};
	uint8_t rec[L1_AFC_LEARN_LEN];

	if (!lrn_dirty)
		return;
	siegsm_irqstate_t st = siegsm_irq_save();

	memcpy(rec, lrn_pending, sizeof(rec));
	lrn_dirty = false;
	siegsm_irq_restore(st);
	if (memcmp(rec, lrn_saved, sizeof(rec)) == 0)
		return;
	int err = l1_afc_learn_save(&io, model_buf, lrn_saved, rec);

	lrn_save_err = err;
	if (err == 0) {
		memcpy(lrn_saved, rec, sizeof(rec));
		lrn_saves++;
	}
}

void l1_afc_track_info(struct gsm_l1_afc_track_info *out) {
	*out = (struct gsm_l1_afc_track_info){
	        .state = trk.state,
	        .afc = trk_afc,
	        .base = trk_base,
	        .correction = trk.f,
	        .x = trk.x,
	        .samples = trk.samples,
	        .index = (uint8_t)trk.index,
	        .n = trk.n,
	        .updates = trk_updates,
	        .large = trk_large,
	};
	out->start = start_v.f;
	out->start_moves = start_v.moves;
	out->learn_samples = lrn.samples;
	out->learn_count = lrn.rec[1];
	out->learn_fits = (uint16_t)(lrn.rec[0x10] | lrn.rec[0x11] << 8);
	out->learn_cond = lrn.cond;
	out->learn_var = lrn.var;
	out->learn_saves = lrn_saves;
	out->learn_save_err = lrn_save_err;
	l1_timing_info(&out->timing, &out->timing_samples, &out->timing_moves, &out->timing_moved);
}

static void sub_load(void) {
	struct l1hw_cal_block e;
	struct l1_afc_src step = {0}, range;

	int step_ret = l1hw_cal_eelite(L1_SUBRANGE_STEP_ID, &e);
	int range_ret = read_full(L1_SUBRANGE_RANGE_ID, sub_buf, sizeof(sub_buf), &range);

	if (step_ret == 0)
		step = (struct l1_afc_src){e.data, e.size, e.version, true};
	sub_status = l1_subrange_parse(&step, &range, &curve, &sub_cal);
	if (sub_status == L1_SUBRANGE_OK)
		sub_next = sub_saved = sub_cal.start;
	/* loaded: the curve is load()'s. */
	sub_loaded = loaded && step_ret != -EAGAIN && range_ret != -EAGAIN;
}

void l1_subrange_start(void) {
	if (l1hw_rf_chip() != L1HW_RF_BRIGHT6PLA) {
		sub_status = L1_SUBRANGE_OFF;
		sub_loaded = false;
	} else {
		if (!loaded)
			load();
		if (!sub_loaded)
			sub_load();
	}
	l1_subrange_reset(&track);
	if (sub_status != L1_SUBRANGE_OK)
		return;
	sub_applied = sub_next;
	l1hw_rf_subrange_set((uint8_t)sub_applied);
}

void l1_subrange_camp(bool camped) {
	if (sub_status == L1_SUBRANGE_OK && status == L1_AFC_OK)
		l1_subrange_track_camp(&track, camped, curve_value);
}

void l1_subrange_measured(void) {
	if (sub_status != L1_SUBRANGE_OK || status != L1_AFC_OK)
		return;
	uint16_t next = l1_subrange_update(&track, &sub_cal, sub_next, curve_value, have_temp, temp_dc);

	if (next != sub_next) {
		sub_next = next;
		sub_moves++;
	}
}

/* Thread (gsm_l1_work()): a move the watch made, written into EEFULL 5436 +0x12, little endian,
 * as the stock's A0B153DE writes it. A failed value isn't tried again until the next move. */
void l1_subrange_save(void) {
	uint16_t next = sub_next;

	if (sub_status != L1_SUBRANGE_OK || next == sub_saved || (sub_has_failed && next == sub_failed))
		return;
	uint8_t le[2] = {(uint8_t)next, (uint8_t)(next >> 8)};
	int err = l1hw_cal_eefull_write(L1_SUBRANGE_RANGE_ID, L1_SUBRANGE_START_AT, le, sizeof(le));

	sub_save_err = err;
	if (err == 0) {
		sub_saved = next;
		sub_saves++;
		sub_has_failed = false;
	} else {
		sub_failed = next;
		sub_has_failed = true;
	}
}

int l1_subrange_step(int dir) {
	if (sub_status != L1_SUBRANGE_OK)
		return -ENODEV;
	uint16_t next = sub_next;

	if (dir > 0 ? next >= sub_cal.high : next <= sub_cal.low)
		return -ERANGE;
	sub_next = (uint16_t)(dir > 0 ? next + 1 : next - 1);
	sub_moves++;
	return 0;
}

void l1_subrange_info(struct gsm_l1_subrange_info *out) {
	*out = (struct gsm_l1_subrange_info){
	        .status = sub_status,
	        .applied = sub_applied,
	        .next = sub_next,
	        .low = sub_cal.low,
	        .high = sub_cal.high,
	        .calibrated = sub_cal.calibrated,
	        .offset = sub_status == L1_SUBRANGE_OK ? l1_subrange_offset(&sub_cal, sub_applied) : 0,
	        .mean = (uint16_t)(track.mean / 1024),
	        .age = track.age,
	        .window_low = sub_cal.window_low,
	        .window_high = sub_cal.window_high,
	        .camped = track.camped,
	        .moves = sub_moves,
	        .saved = sub_saved,
	        .saves = sub_saves,
	        .save_err = sub_save_err,
	};
}

void l1_afc_trial(int32_t offset) {
	trial = offset;
}

int32_t l1_afc_trial_get(void) {
	return trial;
}

uint16_t l1_afc_start(void) {
	return start;
}

void l1_afc_info(int16_t *dc, int32_t *f, uint8_t *st, uint8_t *mode) {
	*dc = temp_dc;
	*f = correction;
	*st = status;
	*mode = cal.mode;
}

bool l1_afc_level_varies(void) {
	return lrn.var > 0x138u;
}

const char *gsm_l1_afc_name(uint8_t status) {
	static const char *const names[] = {
	        [L1_AFC_OK] = "ok",
	        [L1_AFC_NOT_READ] = "not read yet",
	        [L1_AFC_NO_MODEL] = "no EEFULL 5439, start kept at 4800",
	        [L1_AFC_BAD_MODEL] = "EEFULL 5439 refused, start kept at 4800",
	        [L1_AFC_BAD_STATE] = "EEFULL 5437 refused, start kept at 4800",
	        [L1_AFC_NO_CURVE] = "no EELITE 306, start kept at 4800",
	        [L1_AFC_BAD_CURVE] = "EELITE 306 refused, start kept at 4800",
	        [L1_AFC_FALLING] = "EELITE 306 falls (not known), start kept at 4800",
	        [L1_AFC_NO_TEMP] = "no VCXO temperature, start kept at 4800",
	};

	return status < sizeof(names) / sizeof(names[0]) ? names[status] : "?";
}

_Static_assert(GSM_L1_SUBRANGE_OFF == (int)L1_SUBRANGE_OFF &&
               GSM_L1_SUBRANGE_NO_CURVE == (int)L1_SUBRANGE_NO_CURVE, "sub-range statuses");

const char *gsm_l1_subrange_name(uint8_t status) {
	static const char *const names[] = {
	        [L1_SUBRANGE_OK] = "ok",
	        [L1_SUBRANGE_OFF] = "not this transceiver",
	        [L1_SUBRANGE_NO_STEP] = "EELITE 307 missing or refused",
	        [L1_SUBRANGE_NO_RANGE] = "EEFULL 5436 missing or refused",
	        [L1_SUBRANGE_NO_CURVE] = "EELITE 306 missing or refused",
	};

	return status < L1_SUBRANGE_STATUSES && names[status] ? names[status] : "?";
}
