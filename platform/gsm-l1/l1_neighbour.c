/* SPDX-License-Identifier: MIT */
/*
 * The identities of the neighbours during a call (doc/hw/gsm-l1.md "Neighbours during a call") and a
 * packet transfer ("Another cell during a packet transfer"): the idle frame of the channel is made
 * longer at the cost of the one before it, so that a
 * whole FCCH period of a cell with other frame times fits into it. The SCH is there two idle
 * frames on, 52 frames, at the same place.
 */
#include <siegsm/port/l1hw.h>

#include "l1_internal.h"

#define SHIFT      L1_IDLE_SHIFT /* ticks the idle frame starts early */
#define WINDOWS    11u   /* idle frames until every FCCH has gone by once */
#define STRONGEST  6u
#define START_BIAS 6     /* bits, as dsp_fc_get_start_adjusted */
#define START_MIN  (-5)
#define START_LATE 32    /* ticks after the last whole burst */
#define METRIC_MAX 0xCu

static struct {
	enum { SEARCH_OFF, SEARCH_FCCH, SEARCH_SCH } phase;
	struct gsm_l1_channel cell;
	uint8_t windows; /* left */
	uint8_t wait;    /* idle frames left to the SCH's */
	uint16_t at;     /* the burst's tick in the window */
	uint32_t turn;
	uint32_t searched[L1_NB_MAX]; /* the turn of the cell's last search */
	uint8_t level[L1_NB_MAX];     /* its last reported level, 0xFF without */
	/* This idle frame's window: the frame before was cut, and its result is to be read. */
	bool cut, result;
	uint32_t result_frame;
	uint32_t quiet; /* the last frame whose window was left without a monitor */
	bool held;      /* an idle frame went by unused: the windows no longer follow each other */
} search;

void l1_neighbour_reset(void) {
	search.phase = SEARCH_OFF;
	search.cut = search.result = false;
	search.quiet = 0;
	search.turn = 0;
	for (unsigned int i = 0; i < L1_NB_MAX; i++) {
		search.searched[i] = 0;
		search.level[i] = 0xFF;
	}
}

void l1_neighbour_stop(void) {
	search.phase = SEARCH_OFF;
	search.cut = search.result = false;
}

void l1_neighbour_level(unsigned int i, uint8_t rxlev) {
	search.level[i] = rxlev;
}

static bool serving(unsigned int i) {
	return l1.nb[i].c.band == l1.cell.band && l1.nb[i].c.arfcn == l1.cell.arfcn;
}

/* Of the six strongest the one searched longest ago. */
static bool choose(void) {
	int best = -1;

	for (unsigned int i = 0; i < l1.nb_n; i++) {
		unsigned int stronger = 0;

		if (search.level[i] == 0xFF || serving(i))
			continue;
		for (unsigned int k = 0; k < l1.nb_n; k++)
			if (k != i && !serving(k) && search.level[k] != 0xFF &&
			    (search.level[k] > search.level[i] || (search.level[k] == search.level[i] && k < i)))
				stronger++;
		if (stronger < STRONGEST && (best < 0 || search.searched[i] < search.searched[best]))
			best = (int)i;
	}
	if (best < 0)
		return false;
	search.cell = l1.nb[best].c;
	search.searched[best] = ++search.turn;
	search.windows = WINDOWS;
	search.phase = SEARCH_FCCH;
	return true;
}

/* Frames until the channel's idle frame, 0..25. Those of a half-rate channel leave the frame before
 * theirs free too. The packet channel's frame 12 is the PTCCH's. */
static unsigned int to_idle(uint32_t fn) {
	unsigned int idle = l1.dm && l1.dm_tn & 1u ? 12u : 25u;

	if (l1.dm && gsm_l1_half_rate(l1.dm_chan_nr))
		idle = l1.dm_chan_nr & 8u ? 13u : 25u;
	return (idle + 26u - fn % 26u) % 26u;
}

static bool wanted(void) {
	bool channel = l1.dm ? l1.dm_tch && l1.tch_phase == 2u && !l1.tch_restart && !l1.freq_pending : l1_pdch_steady();

	return l1.mode == L1_MODE_CAMP && channel && !l1.reset_wait && l1.ho.phase == L1_HO_OFF && l1.nb_n != 0;
}

bool l1_neighbour_quiet(uint32_t next) {
	if (search.cut)
		return true;
	if (to_idle(next) != 1u)
		return false;
	if (!wanted())
		return L1_IDLE_FRAME_EMPTY && l1.dm_tch && !gsm_l1_half_rate(l1.dm_chan_nr);
	search.quiet = l1.frames + 1u;
	return true;
}

bool l1_neighbour_waits(void) {
	return search.cut;
}

bool l1_neighbour_idle(void) {
	return search.result && l1.frames + 2u == search.result_frame;
}

static void tell(uint8_t bsic) {
	struct gsm_l1_msg ind = {.type = GSM_L1_NEIGH_ID_IND};

	ind.neigh_id.cell = search.cell;
	ind.neigh_id.bsic = bsic;
	(void)l1_ring_put(&l1.ind, &ind);
	search.phase = SEARCH_OFF;
}

static void missed(void) {
	search.phase = SEARCH_FCCH;
	if (search.windows == 0)
		tell(GSM_L1_BSIC_NONE);
}

static void read_result(void) {
	uint16_t start, sch[4];
	int16_t position;

	search.result = false;
	if (search.phase == SEARCH_FCCH) {
		if (!l1_dsp_fcch_position(&start)) {
			missed();
			return;
		}
		int32_t bits = (int16_t)start - START_BIAS, at = bits * 8;

		if (bits < START_MIN || at > (int32_t)L1HW_TPU_FRAME_TICKS + START_LATE) {
			missed();
			return;
		}
		search.at = (uint16_t)(at < 0 ? 0 : at > (int32_t)L1HW_TPU_FRAME_TICKS ? (int32_t)L1HW_TPU_FRAME_TICKS : at);
		search.wait = 1;
		search.phase = SEARCH_SCH;
	} else if (search.phase == SEARCH_SCH) {
		if (l1_dsp_sch_done(sch, &position) && sch[1] == 0 && sch[0] <= METRIC_MAX)
			tell(l1_sch_bsic(sch));
		else
			missed();
	}
}

/* The frame start, after everything else that may use the DSP's pipe or set the frame's length. */
void l1_neighbour_frame(void) {
	static const uint16_t init[] = {1, 0x73, 0x21}; /* MODE, THRSH, HYST */

	if (search.cut) {
		search.cut = false;
		l1_frame_shift(L1HW_TPU_FRAME_TICKS + SHIFT);
		l1hw_tpu_mid_irq_tick(L1_MID_FRAME_TICKS + SHIFT);
		return;
	}
	if (search.result && l1.frames == search.result_frame)
		read_result();
	if (to_idle(l1.fn) != 1u)
		return;
	/* A late INT0 leaves too little of the shortened frame to set up
	 * FC_INIT and its window. Keep the serving channel for this turn. */
	if (search.quiet != l1.frames || !wanted() || l1.shift_frame == l1.frames ||
	    l1_dsp_pending() || l1hw_tpu_counter() > 2166u) {
		search.held = true;
		return;
	}
	if (search.held && search.phase != SEARCH_OFF) {
		search.phase = SEARCH_FCCH;
		search.windows = WINDOWS;
	}
	search.held = false;
	if (search.phase == SEARCH_OFF && !choose())
		return;
	if (search.phase == SEARCH_SCH) {
		if (search.wait) {
			search.wait--;
			return;
		}
		l1_dsp_sch_arm();
		l1_prepare_search();
	} else {
		search.windows--;
		l1_dsp_fcch_arm();
		l1_prepare_search();
		if (l1_dsp_send(L1_CMD_FC_INIT, init, 3) != 0) {
			search.held = true;
			return;
		}
	}
	search.cut = search.result = true;
	search.result_frame = l1.frames + 3u;
	l1_frame_shift(L1HW_TPU_FRAME_TICKS - SHIFT);
	l1hw_tpu_mid_irq_tick(L1_MID_FRAME_TICKS - SHIFT);
}

bool l1_neighbour_window(unsigned int bank) {
	if (!search.cut)
		return false;
	l1_slots_receive_sync(bank, search.cell);
	if (search.phase == SEARCH_SCH)
		l1_publish_neighbour_sch(bank, search.at);
	else
		l1_publish_neighbour_fcch(bank);
	return true;
}
