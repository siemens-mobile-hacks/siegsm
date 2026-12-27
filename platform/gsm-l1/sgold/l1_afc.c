/* SPDX-License-Identifier: MIT */
/*
 * The crystal at run time (l1_afc.h, l1_internal.h): the model's block read once, the start value
 * worked out from the board's temperature for every search (thread), and the loop fed and
 * stepped by the frame interrupts. The stock also learns the crystal into EEFULL 5006; FW89
 * doesn't write that block.
 */
#include <errno.h>

#include <siegsm/port/l1hw.h>

#include "l1_afc.h"
#include "l1_internal.h"

static struct l1_afc_cal cal;
static enum l1_afc_status cal_status = L1_AFC_NOT_READ;
static bool loaded;

static volatile uint16_t start = L1_AFC_DEFAULT;
static volatile uint8_t status = L1_AFC_NOT_READ;
static volatile int16_t temp_dc;
static volatile int32_t model;
static volatile int32_t trial;

static struct l1_afc_track trk;
static struct l1_afc_track left; /* the old cell's, during a handover */
static uint32_t frames; /* since the last update */
static volatile uint16_t applied;
static volatile int32_t base;
static volatile uint32_t updates, large;

#define PAGING_LEAD 3   /* the update's frames into the paging block */
#define TRAFFIC_GOOD 0x147u
#define PACKET_GOOD  0x157u
#define LARGE        150

static void load(void) {
	uint8_t data[L1_AFC_MODEL_SIZE];
	uint32_t len;
	uint8_t version;

	loaded = true;
	cal_status = l1hw_cal_eefull(L1_AFC_MODEL_ID, data, sizeof(data), &len, &version) != 0
	                     ? L1_AFC_NO_MODEL
	                     : l1_afc_parse(data, len, version, &cal);
}

void l1_afc_update(void) {
	int dk = 0;

	if (!loaded)
		load();
	int err = l1hw_temperature_dk(&dk);

	if (err == 0)
		temp_dc = (int16_t)(dk - 2730);
	if (cal_status != L1_AFC_OK || err) {
		status = cal_status != L1_AFC_OK ? cal_status : L1_AFC_NO_TEMP;
		start = L1_AFC_DEFAULT;
		return;
	}
	model = l1_afc_model(&cal, dk);
	start = l1_afc_value(&cal, (trk.credit < 3u ? model : trk.f) + trial);
	status = L1_AFC_OK;
}

void l1_afc_temperature(int err, int dk) {
	if (err == 0 && loaded && cal_status == L1_AFC_OK)
		model = l1_afc_model(&cal, dk);
}

static uint16_t apply(void) {
	applied = (uint16_t)(l1_afc_value(&cal, trk.f) | 0x8000u);
	return applied;
}

static uint16_t count_update(void) {
	updates++;
	large += trk.x >= LARGE || trk.x <= -LARGE;
	return apply();
}

void l1_afc_radio_start(void) {
	l1_afc_track_init(&trk);
}

void l1_afc_search_start(uint8_t band) {
	if (status != L1_AFC_OK)
		return;
	l1_afc_track_search(&trk, band, model + trial);
	base = trk.f;
	applied = 0;
	start = l1_afc_value(&cal, trk.f);
}

uint16_t l1_afc_handover_start(uint8_t band) {
	left = trk;
	if (status != L1_AFC_OK)
		return 0;
	trk.credit = 3; /* a handover's search goes on from the correction in use */
	l1_afc_track_search(&trk, band, trk.f);
	return apply();
}

uint16_t l1_afc_handover_return(void) {
	trk = left;
	frames = 0;
	return status == L1_AFC_OK ? apply() : 0;
}

uint16_t l1_afc_sync(int16_t freq) {
	if (status != L1_AFC_OK || trk.state != L1_AFC_TRACK_SEARCH)
		return 0;
	l1_afc_track_sync(&trk, freq);
	return count_update();
}

static uint8_t paging_period(uint8_t n) {
	return n >= 2 && n <= 9 ? n : 2;
}

static void enter(uint8_t state, uint8_t band, uint8_t n) {
	l1_afc_track_enter(&trk, state, band, paging_period(n));
	frames = 0;
}

void l1_afc_camp_start(uint8_t band, uint8_t n) {
	if (status == L1_AFC_OK)
		enter(L1_AFC_TRACK_IDLE, band, n);
}

bool l1_afc_burst(enum l1_sync_use use, uint16_t freq, uint16_t quality, uint16_t kind) {
	(void)kind;
	if (status != L1_AFC_OK)
		return false;
	switch (use) {
		case L1_SYNC_IDLE:
			if (trk.state != L1_AFC_TRACK_IDLE)
				return false;
			l1_afc_track_burst(&trk, (int16_t)freq, quality, 0);
			return true;
		case L1_SYNC_CHANNEL:
		case L1_SYNC_TRAFFIC:
			if (trk.state != L1_AFC_TRACK_ACCESS && trk.state != L1_AFC_TRACK_TRAFFIC &&
			        trk.state != L1_AFC_TRACK_DEDICATED)
				return false;
			l1_afc_track_burst(&trk, (int16_t)freq, quality, use == L1_SYNC_TRAFFIC ? TRAFFIC_GOOD : 0);
			return true;
		case L1_SYNC_PACKET:
			if (trk.state != L1_AFC_TRACK_PACKET)
				return false;
			l1_afc_track_burst(&trk, (int16_t)freq, quality, PACKET_GOOD);
			return true;
		default:
			return false;
	}
}

uint16_t l1_afc_camp_frame(uint8_t state, uint8_t band, uint8_t n, bool due) {
	int16_t k;

	if (status != L1_AFC_OK || trk.state < L1_AFC_TRACK_IDLE)
		return 0;
	if (state != trk.state)
		enter(state, band, n);
	trk.n = paging_period(n);
	frames++;
	if (state == L1_AFC_TRACK_TRAFFIC || state == L1_AFC_TRACK_PACKET) {
		k = 52;
	} else {
		k = state == L1_AFC_TRACK_IDLE ? (int16_t)(51 * trk.n) : 51;
		due = frames >= (uint32_t)k;
	}
	if (!due)
		return 0;
	frames = 0;
	if (state == L1_AFC_TRACK_IDLE) {
		if (!trk.count) /* the stock counts on a word in every interval */
			return 0;
		l1_afc_track_update(&trk, (int16_t)(k - PAGING_LEAD), k);
	} else {
		l1_afc_track_update(&trk, k, 0);
	}
	return count_update();
}

void l1_afc_slept(uint32_t slept) {
	frames += slept;
}

void l1_afc_track_info(struct gsm_l1_afc_track_info *out) {
	*out = (struct gsm_l1_afc_track_info){
	        .state = trk.state,
	        .afc = applied,
	        .base = base,
	        .correction = trk.f,
	        .x = trk.x,
	        .samples = trk.samples,
	        .index = trk.index,
	        .n = trk.n,
	        .updates = updates,
	        .large = large,
	        .start = trk.credit < 3u ? model : trk.f,
	};
	l1_timing_info(&out->timing, &out->timing_samples, &out->timing_moves, &out->timing_moved);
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
	*f = model;
	*st = status;
	*mode = 0;
}

const char *gsm_l1_afc_name(uint8_t st) {
	static const char *const names[] = {
	        [L1_AFC_OK] = "ok",
	        [L1_AFC_NOT_READ] = "not read yet",
	        [L1_AFC_NO_MODEL] = "no EEFULL 5006, start kept at 4800",
	        [L1_AFC_BAD_MODEL] = "EEFULL 5006 refused, start kept at 4800",
	        [L1_AFC_NO_TEMP] = "no board temperature, start kept at 4800",
	};

	return st < sizeof(names) / sizeof(names[0]) ? names[st] : "?";
}

/* What only the SGOLD2 has: the learning into EEFULL 5439, the predictor by the transmit power, and
 * the Bright 6PLA's crystal sub-range. */
bool l1_afc_level_varies(void) {
	return false;
}
void l1_afc_serving_level(uint16_t eighths) {
	(void)eighths;
}
void l1_afc_tx_level(uint8_t pcl) {
	(void)pcl;
}
void l1_afc_learn_save_now(void) {}
int l1_afc_learn_request(void) {
	return -ENODEV;
}
void l1_subrange_start(void) {}
void l1_subrange_camp(bool camped) {
	(void)camped;
}
void l1_subrange_measured(void) {}
void l1_subrange_save(void) {}
int l1_subrange_step(int dir) {
	(void)dir;
	return -ENODEV;
}
void l1_subrange_info(struct gsm_l1_subrange_info *out) {
	*out = (struct gsm_l1_subrange_info){.status = GSM_L1_SUBRANGE_OFF};
}
const char *gsm_l1_subrange_name(uint8_t st) {
	(void)st;
	return "not this transceiver";
}
