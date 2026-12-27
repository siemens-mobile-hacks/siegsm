/* SPDX-License-Identifier: MIT */
/*
 * Camped on a cell: the frame step that receives the BCCH and CCCH blocks and the dedicated
 * channel's, measures the serving and the neighbour cells and sends the access bursts and uplink
 * blocks (the positions are 3GPP TS 45.002 3.3.2-3.3.3; the command pattern is the stock's,
 * gsm-l1-dsp.md fact 6).
 */
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_afc.h"
#include "l1_internal.h"
#include "l1_level.h"
#include "l1_timing.h"

#define BCCH_FIRST 2u /* T3 2-5 */
#define MF         51u
#define SACCH_MF   102u /* the SACCH multiframe: two control multiframes */
#define BLOCK      4u   /* bursts a block */

/* CCCH block starts (T3) in the control multiframe. */
static const uint8_t CCCH_NON_COMBINED[] = {6, 12, 16, 22, 26, 32, 36, 42, 46};
static const uint8_t CCCH_COMBINED[] = {6, 12, 16};

static bool in_block(unsigned int pos, unsigned int start, unsigned int modulo) {
	return (pos + modulo - start) % modulo < BLOCK;
}

static unsigned int block_pos(unsigned int pos, unsigned int start, unsigned int modulo) {
	return (pos + modulo - start) % modulo;
}

/* The start of the CCCH block at t3, or 0xFF. */
static unsigned int ccch_block(unsigned int t3, bool combined) {
	const uint8_t *starts = combined ? CCCH_COMBINED : CCCH_NON_COMBINED;
	unsigned int n = combined ? 3u : 9u;

	for (unsigned int i = 0; i < n; i++)
		if (in_block(t3, starts[i], MF))
			return starts[i];
	return 0xFFu;
}

/* ---- DRX (D86) ---- */

#define DRX_WAKE        3u    /* frames from the wake to the block: the empty window, the RF init */
#define DRX_MONITORS    3u    /* monitor windows after a block; the last one's results never come */
#define REST_FRAMES     457u  /* EL71 A09844BE: 459 without a receive, less the 2 the stock leaves */
#define DRX_BCCH_FRAMES 6400u /* about 29.5 s: a BCCH block at least every 30 s */

/* The paging plan of layer 23, checked against the cell's SI3 as layer 1 read it since the
   camp, as l1_cbch_can_preempt() does. */
static bool drx_plan(void) {
	unsigned int blocks = l1.cbch_combined ? 3u : 9u;

	return l1.cbch_period >= 2 && l1.cbch_period <= 9 && l1.cbch_period == l1.si3_period &&
	       l1.cbch_combined == l1.si3_combined &&
	       l1.ccch_mode == (l1.cbch_combined ? GSM_L1_CCCH_COMBINED : GSM_L1_CCCH_NON_COMBINED) &&
	       l1.paging_block < blocks * l1.cbch_period && l1.paging_extended < blocks * l1.cbch_period;
}

static bool drx_active(void) {
	return l1.mode == L1_MODE_CAMP && l1.have_fn && drx_plan() && l1.page_mode != L1_PAGE_REORG &&
	       !l1.dm && l1.pdch_tn == GSM_L1_PDCH_NONE && !l1_pdch_busy() && !l1.rach_pending &&
	       l1.tx_kind == L1_TX_NONE && !l1.grant_wait && l1.probe.phase == PROBE_OFF &&
	       !l1.cbch_enabled && !l1.cbch_shift && !l1.reset_wait;
}

/* The start of a paging block of the plan (multiframe * blocks + CCCH block) in the multiframe
   that starts at mf_fn (TS 45.002 6.5.3), or UINT32_MAX when that multiframe hasn't it. */
static uint32_t plan_block(uint32_t mf_fn, unsigned int block) {
	unsigned int blocks = l1.cbch_combined ? 3u : 9u;
	const uint8_t *starts = l1.cbch_combined ? CCCH_COMBINED : CCCH_NON_COMBINED;

	if ((mf_fn % GSM_L1_HYPERFRAME) / MF % l1.cbch_period != block / blocks)
		return UINT32_MAX;
	return mf_fn + starts[block % blocks];
}

/* Whether the own paging block starts at fn; with extended paging, the one two on too. */
static bool paging_start(uint32_t fn, bool extended) {
	uint32_t mf = fn - fn % MF;

	return plan_block(mf, l1.paging_block) == fn ||
	       (extended && plan_block(mf, l1.paging_extended) == fn);
}

static bool bcch_due(uint32_t fn) {
	return fn - l1.drx_bcch_fn >= DRX_BCCH_FRAMES;
}

/* The first block DRX reads from fn on. */
static uint32_t drx_next(uint32_t fn) {
	bool extended = l1.page_mode == L1_PAGE_EXTENDED, bcch = bcch_due(fn);
	uint32_t best = UINT32_MAX;

	for (uint32_t mf = fn - fn % MF, i = 0; i <= l1.cbch_period + 1u && best == UINT32_MAX;
	        i++, mf += MF) {
		uint32_t at[3] = {plan_block(mf, l1.paging_block),
		        extended ? plan_block(mf, l1.paging_extended) : UINT32_MAX,
		        bcch ? mf + BCCH_FIRST : UINT32_MAX};
		for (unsigned int k = 0; k < 3; k++)
			if (at[k] != UINT32_MAX && at[k] >= fn && at[k] < best)
				best = at[k];
	}
	return best;
}

/* The page mode of a message on the own paging subchannel (TS 44.018 9.1.18-9.1.22, 9.1.20:
   the octet after the message type, bits 1-2). */
static void read_page_mode(const uint8_t *b) {
	if (b[1] != 0x06u)
		return;
	switch (b[2]) {
		case 0x21: /* paging request type 1 */
		case 0x22: /* type 2 */
		case 0x24: /* type 3 */
		case 0x3F: /* immediate assignment */
		case 0x39: /* immediate assignment extended */
		case 0x3A: /* immediate assignment reject */
			if ((b[3] & 3u) != 3u) /* 3: same as before */
				l1.page_mode = b[3] & 3u;
			break;
		default:
			break;
	}
}

/* The frames from the next one on in which nothing is received. */
static uint32_t drx_rest(void) {
	if (!drx_active() || l1.drx_wake || l1.drx_monitors || l1.rx_bursts || !l1.drx_win_empty ||
	        l1.drx_win_fn != l1.fn + 1u)
		return 0;
	/* Only the frame interrupt drains the requests: one just queued must not sleep. */
	if (l1.req.head != l1.req.tail)
		return 0;
	uint32_t from = l1.fn + 1u;
	uint32_t block = drx_next(from);

	/* A block closer than the wake-up's frames is received awake, not slept over. */
	return block == UINT32_MAX || block - from <= DRX_WAKE ? 0 : block - DRX_WAKE - from;
}

uint32_t gsm_l1_sleep_frames(void) {
	if (l1.drx_dsp || l1_dsp_pending())
		return 0;
	if (l1.mode == L1_MODE_IDLE)
		return l1.idle_rest && !l1.reset_wait && !l1.reset_conf && l1.req.head == l1.req.tail ? REST_FRAMES : 0;
	for (unsigned int i = 0; i < 3; i++)
		if (l1.hist[i].serving || l1.hist[i].neighbours)
			return 0;
	return drx_rest();
}

/* Nothing for the DSP yet, though the next block is near. */
static bool waits_for_block(void) {
	if (l1.mode != L1_MODE_CAMP)
		return l1.drx_wake != 0;
	return drx_active() && !l1.rx_bursts && !l1.drx_monitors && !l1.drx_dsp && !l1_dsp_pending() &&
	       l1.req.head == l1.req.tail;
}

/* The clock goes on with the next block's command, as in the stock, not with the RF init before it. */
void l1_rest_clock(void) {
	l1.dsp_rests = gsm_l1_sleep_frames() != 0 || (l1.dsp_rests && waits_for_block());
	l1.dsp_off = l1hw_dsp_rest(l1.dsp_rests);
}

void l1_rf_power(bool on) {
	if (on != l1.rf_off || !l1hw_rf_board_power(on))
		return;
	l1.rf_off = !on;
	if (on) {
		l1.drx_info.rf_off_frames += l1.frames - l1.rf_off_at;
	} else {
		l1.drx_info.rf_off++;
		l1.rf_off_at = l1.frames;
	}
}

/* The receiver on again in time for the next block (doc/hw/clocks.md fact 39), or at once for
 * anything else to do. */
static void drx_wake_up(void) {
	uint32_t next = l1.fn + 1u;

	if (l1.rf_off && !l1.drx_wake &&
	    (!drx_active() || l1.req.head != l1.req.tail || drx_next(next) - next < DRX_WAKE))
		l1.drx_wake = 2;
}

/* EL71 A0A6F874: BB_OFF and IDLE once a block is read, where they are safe (gsm-l1-dsp.md fact 30);
 * no IDLE while sound runs, which it can stop for good (A0A763F4, fact 69). */
void l1_rest_dsp(void) {
	if (!l1.idle_rest && !drx_active())
		l1.drx_dsp = 0;
	if (l1.drx_dsp == 2u && !l1hw_dsp_idle_ok())
		l1.drx_dsp = 0;
	if (!l1.drx_dsp || l1_dsp_pending())
		return;
	if (l1_dsp_send(l1.drx_dsp == 1u ? L1_CMD_BB_OFF : L1_CMD_IDLE, NULL, 0) == 0)
		l1.drx_dsp = l1.drx_dsp == 1u ? 2 : 0;
}

/* EL71 A0A6FBA4: the neighbours at every other wake-up, or at each while the level varies. */
static void drx_measure(void) {
	l1.drx_measured = !l1.drx_measured || l1_afc_level_varies();
	if (l1.drx_measured) {
		l1.drx_monitors = DRX_MONITORS;
		l1.drx_info.rounds++;
	}
}

void gsm_l1_slept(uint32_t frames) {
	if (l1.have_fn)
		l1.fn += frames;
	for (unsigned int i = 0; i < 3; i++)
		l1.hist[i].serving = l1.hist[i].neighbours = false;
	l1.rf_off_at -= frames;
	l1.drx_info.sleeps++;
	l1.drx_info.frames += frames;
	if (l1.mode == L1_MODE_IDLE) /* idle_frame() starts the receiver for a request */
		return;
	if (!l1.rf_off) /* otherwise drx_wake_up() finds the block */
		l1.drx_wake = 2;
	l1_timing_slept(frames);
	l1_afc_slept(frames);
}

void gsm_l1_sleep_info(struct gsm_l1_sleep_info *out) {
	*out = l1.drx_info;
	out->drx = drx_active();
	out->page_mode = l1.page_mode;
	out->plan = drx_plan();
	out->period = l1.cbch_period;
	out->si3_period = l1.si3_period;
	out->block = l1.paging_block;
}

/* The SDCCH sub-channel's block starts: SDCCH downlink and uplink (T3), and SACCH (a position
 * in the SACCH multiframe, which wraps past its end for the uplink). */
static unsigned int dl_sdcch(bool sdcch8, unsigned int s) {
	return sdcch8 ? 4u * s : 22u + 4u * s + (s >= 2u ? 2u : 0u);
}
static unsigned int ul_sdcch(bool sdcch8, unsigned int s) {
	return (dl_sdcch(sdcch8, s) + 15u) % MF;
}
static unsigned int dl_sacch(bool sdcch8, unsigned int s) {
	unsigned int half = sdcch8 ? 4u : 2u;

	return (sdcch8 ? 32u : 42u) + 4u * (s % half) + (s >= half ? MF : 0u);
}
static unsigned int ul_sacch(bool sdcch8, unsigned int s) {
	return (dl_sacch(sdcch8, s) + 15u) % SACCH_MF;
}

/* TS 45.008 8.4.1: SDCCH subchannels share a reporting boundary.
 * Their own SACCH bursts start at different points in that period. */
bool l1_report_period_start(uint32_t fn) {
	if (l1.dm_tch)
		return fn % 104u == 13u * gsm_l1_tch_phase(l1.dm_chan_nr, l1.dm_tn);
	return fn % SACCH_MF == (l1.dm_sdcch8 ? 12u : 37u);
}

bool l1_rach_frame_ok(uint32_t fn) {
	unsigned int t3 = fn % MF;

	/* TS 45.002 section 7: exclude SDCCH/4 and SACCH/C4 only when they
	 * share TS0. Until the cell layout is known, reserve their slots. */
	return l1.ccch_mode == GSM_L1_CCCH_NON_COMBINED || t3 == 4u || t3 == 5u ||
	       (t3 >= 14u && t3 <= 36u) || t3 == 45u || t3 == 46u;
}

void l1_camp(void) {
	l1.mode = L1_MODE_CAMP;
	l1.tsc = l1.bsic & 7u;
	l1_camp_gain_start();
	l1_timing_camp_start();
}

/* ---- the downlink timing (l1_timing.h) ---- */


static struct l1_timing_track timing;
static struct l1_timing_channel timing_channel;
static uint8_t timing_state; /* the AFC's state timing_channel runs for, 0 none */
static bool timing_burst;    /* a burst was received since the last check */
static uint32_t timing_frames;
static int32_t timing_pending; /* ticks still to move a frame by */

void l1_timing_camp_start(void) {
	uint32_t updates = timing.updates, moves = timing.moves;
	int32_t moved = timing.moved;

	l1_timing_reset(&timing);
	timing.updates = updates;
	timing.moves = moves;
	timing.moved = moved;
	timing_frames = 0;
	timing_pending = 0;
	timing_state = 0;
}

void l1_timing_channel_restart(void) {
	timing_state = 0;
}

/* EL71 A0A6F42E, A0BAE330, A0BAE12E and A0BAFE66 (gsm-l1-rf.md fact 55). */
void l1_sync_burst(enum l1_sync_use use) {
	uint16_t freq = l1hw_dsp_shared_get(L1_W_BLOCK_FREQ);
	uint16_t level = use == L1_SYNC_PACKET ? 0 : l1hw_dsp_shared_get(L1_W_BURST_LEVEL);
	uint16_t quality = l1_timing_quality(l1hw_dsp_shared_get(L1_W_BURST_QUALITY));

	timing_burst = true;
	if (!l1_afc_word_fresh(use == L1_SYNC_TIMING ? 0 : freq, level))
		return;
	if (use == L1_SYNC_TIMING || use == L1_SYNC_IDLE)
		(void)l1_timing_sample(&timing, quality, (int16_t)l1hw_dsp_shared_get(L1_W_BURST_TIMING));
	else
		(void)l1_timing_channel_sample(&timing_channel, quality, (int16_t)l1hw_dsp_shared_get(L1_W_BURST_TIMING));
	if (use != L1_SYNC_TIMING && l1_afc_burst(use, freq, quality, l1hw_dsp_shared_get(L1_W_BURST_KIND)))
		l1hw_dsp_shared_set(L1_W_BLOCK_FREQ, l1_afc_word_taken(freq));
}

static uint8_t timing_step(uint8_t state) {
	switch (state) {
		case L1_AFC_TRACK_TRAFFIC:
			return L1_TIMING_STEP_TRAFFIC;
		case L1_AFC_TRACK_DEDICATED:
			return L1_TIMING_STEP_DEDICATED;
		case L1_AFC_TRACK_PACKET:
			return L1_TIMING_STEP_PACKET;
		default:
			return L1_TIMING_STEP_ACCESS;
	}
}

/*
 * Mid-frame interrupt, after the camp's step: every 51 n idle frames (n the paging period) the
 * update, whose mean moves the frame's end by that many ticks, as the stock's A0984810 does at
 * its next frame; on a channel the check after each frame with a burst. A move waits while a CBCH
 * on another timeslot has moved the frame, and in a frame whose length is already another one.
 */
void l1_timing_camp_frame(uint8_t state, uint8_t n) {
	bool idle = state == L1_AFC_TRACK_IDLE, burst = timing_burst;
	int move = 0;

	timing_burst = false;
	if (state != timing_state) {
		timing_state = state;
		timing.sum = 0;
		timing.count = 0;
		timing_frames = 0;
		timing_pending = 0;
		if (!idle)
			l1_timing_channel_start(&timing_channel, timing_step(state));
		burst = false;
	}
	if (idle) {
		if (++timing_frames >= 51u * (n >= 2 && n <= 9 ? n : 2u)) {
			timing_frames = 0;
			timing_pending += l1_timing_update(&timing);
		}
	} else if (burst && (move = l1_timing_channel_check(&timing_channel)) != 0) {
		timing.moves++;
		timing.moved += move;
		timing_pending += move;
	}
	if (timing_pending && !l1.cbch_shift && l1.shift_frame != l1.frames) {
		l1_frame_length((uint32_t)((int32_t)L1HW_TPU_FRAME_TICKS + timing_pending));
		timing_pending = 0;
	}
}

void l1_timing_slept(uint32_t frames) {
	timing_frames += frames;
}

void l1_timing_info(int16_t *last, uint16_t *samples, uint32_t *moves, int32_t *moved) {
	bool channel = timing_state && timing_state != L1_AFC_TRACK_IDLE;

	*last = channel ? (int16_t)timing_channel.last : timing.last;
	*samples = channel ? (uint16_t)timing_channel.samples : timing.samples;
	*moves = timing.moves;
	*moved = timing.moved;
}

/* ---- results of the window that ran last frame (its record is two interrupts old) ---- */

/*
 * The serving cell's level from a burst the DSP equalised: word 0x8A of the per-frame block the
 * stock reads after every burst (T-EL71-IDLE 7.3105 s). With the AGC it is read with its window's
 * gain (l1_level.h), and the camp's RXLEV comes from the serving monitors (l1_read_monitors()). The
 * S68 has its fixed gains and this reading.
 */
void l1_read_burst_level(void) {
	int16_t level = (int16_t)l1hw_dsp_shared_get(L1_W_BURST_LEVEL);

	if (!l1_agc_on() && level > 0)
		l1.rxlev = l1_rxlev_of(level);
}

/* The camp's burst. Without a paging plan the own block isn't known: every CCCH block counts. */
static void camp_sync_burst(void) {
	if (!l1.rx_bursts || l1.fn - l1.rx_fn >= BLOCK)
		return;
	if (l1.dm) {
		l1_sync_burst(L1_SYNC_CHANNEL);
		return;
	}
	if (l1.rx_carrier.arfcn != l1.cell.arfcn || l1.rx_carrier.band != l1.cell.band)
		return;
	if (l1.afc_access)
		l1_sync_burst(L1_SYNC_CHANNEL);
	else if (l1.rx_chan_nr == GSM_L1_CHAN_BCCH)
		l1_sync_burst(L1_SYNC_TIMING);
	else if (l1.rx_chan_nr == GSM_L1_CHAN_CCCH && (!drx_plan() || paging_start(l1.rx_fn, false)))
		l1_sync_burst(L1_SYNC_IDLE);
}

/* The downlink block, read at the mid-frame interrupt of its fourth burst's frame (the DSP
 * decodes the burst's samples first); given up four frames later. */
static void poll_dl_block(bool early);

/*
 * The stock's early end of a block (gsm-l1-dsp.md fact 61): at the mid-frame interrupt of a
 * BCCH or paging block's first burst, and again of its second, the DSP may have decoded it
 * already (EL71 FUN_a0a6f770, FUN_a0a6f78a); the block is read then and its other bursts are
 * left to the air. Otherwise the block is received whole. In DRX only: the stock's idle jobs
 * 1, 3 and 4 (FUN_a0982436); FW89 reads every block of the awake camp in full as before.
 */
static void drx_early_block(void) {
	uint32_t k = l1.fn - l1.rx_fn;

	if (!l1.rx_bursts || k > 1u || l1.dm || l1.pdch_tn != GSM_L1_PDCH_NONE ||
	    (l1.rx_chan_nr != GSM_L1_CHAN_CCCH && l1.rx_chan_nr != GSM_L1_CHAN_BCCH) ||
	    !l1_dsp_dl_early(k + 1u))
		return;
	poll_dl_block(true);
	if (l1.rx_bursts)
		return;
	drx_measure();
	l1.drx_info.early[k]++;
}

/* The bursts of an SDCCH or its SACCH: the block's RXLEV is their mean, or the last one's again
 * when none has a valid level. */
static struct {
	uint32_t sum;
	uint8_t n;
} block_level;

static void dedicated_level(void) {
	struct l1_burst b;

	if (!l1.rx_bursts || l1.fn < l1.rx_fn || l1.fn >= l1.rx_fn + BLOCK)
		return;
	if (l1.fn == l1.rx_fn)
		memset(&block_level, 0, sizeof(block_level));
	if (!l1_call_burst(&b, true) || !l1_level_counts(b.c))
		return;
	block_level.sum += b.power;
	block_level.n++;
}

static void dedicated_rxlev(void) {
	if (block_level.n)
		l1.rxlev = l1_agc_rxlev((int32_t)(block_level.sum / block_level.n));
	memset(&block_level, 0, sizeof(block_level));
}

/* EL71 A0B22C9A: the camp's bursts move the cell's gain at their block's end, and the first level
 * of a period is the learning's. */
static void camp_burst_level(void) {
	struct l1_burst b;

	if (!l1.dsp_off && l1_level_take(&b) && l1_call_gain_add(&b) == 1u)
		l1_afc_serving_level(b.power);
}

/* EL71 A0B22A64; between an access burst and its channel the blocks don't move the gain (A0B2307E),
 * the monitors do. */
static void camp_block_gain(void) {
	if (!l1.dm && !l1.afc_access)
		l1_call_gain_move();
}

/* EL71 A0B1B75C takes the own paging block of every paging period. */
static void paging_level(void) {
	uint16_t raw = l1_level_word();

	if (l1_agc_on() && raw <= L1_BURST_LEVEL_MAX)
		l1_tx_pdch_idle_level(l1_agc_power(l1.cell, l1.rx_gain, (int16_t)(raw >> 2)), l1.cbch_period);
}

static void poll_dl_block(bool early) {
	struct gsm_l1_msg ind;
	unsigned int status;

	if (l1.rx_bursts == 0 || (!early && l1.fn < l1.rx_fn + BLOCK - 1u))
		return;
	memset(&ind, 0, sizeof(ind));
	if (l1_dsp_dl_block(ind.data_ind.block, &status, &ind.data_ind.num_biterr)) {
		ind.type = GSM_L1_DATA_IND;
		ind.data_ind.cell = l1.rx_carrier;
		ind.data_ind.chan_nr = l1.rx_chan_nr;
		ind.data_ind.link_id = l1.rx_link_id;
		ind.data_ind.fn = l1.rx_fn;
		l1_read_burst_level();
		if (l1.dm)
			dedicated_rxlev();
		camp_block_gain();
		ind.data_ind.rx_level = l1.rxlev;
		ind.data_ind.fire_crc = status & 0x02u ? GSM_L1_CRC_BAD : GSM_L1_CRC_OK; /* bit 1: the block's CRC */
		const uint8_t *b = ind.data_ind.block;
		if (l1.dm && l1.rx_chan_nr == l1.dm_chan_nr && (l1.rx_link_id & GSM_L1_LINK_SACCH) &&
		    ind.data_ind.fire_crc == GSM_L1_CRC_OK) {
			l1_tx_param(b[0], b[1]);
			l1_sacch_options(b);
		}
		if (l1.rx_chan_nr == GSM_L1_CHAN_BCCH && ind.data_ind.fire_crc == GSM_L1_CRC_OK &&
		    b[1] == 6 && b[2] == 0x1b) {
			bool valid = (b[0] & 3u) == 1 && (b[0] >> 2) >= 12 && (b[10] & 7u) <= 1;
			l1.cbch_reserved = valid && (b[10] & 0x38u) != 0;
			l1.si3_period = valid ? (b[11] & 7u) + 2 : 0;
			l1.si3_combined = b[10] & 1u;
			l1_cell_options(b[13], false);
		}
		if (l1.rx_chan_nr == GSM_L1_CHAN_CCCH && drx_plan() && paging_start(l1.rx_fn, false)) {
			if (ind.data_ind.fire_crc == GSM_L1_CRC_OK) {
				read_page_mode(b);
				paging_level();
				l1.drx_info.decoded++;
			} else {
				l1.drx_info.crc_bad++;
			}
		}
		(void)l1_ring_put(&l1.ind, &ind);
		l1.rx_bursts = 0;
		l1.pdch_stat.cell_read++;
		l1.block_read = true; /* the DSP is in its receive state, just after a block (l1_sched.c) */
		l1.drx_dsp = drx_active();
		l1hw_dsp_flags_clear(0x0002u); /* the stock's "block taken" (w8 = 2 after each CCH_RX) */
	} else if (l1.fn >= l1.rx_fn + 2u * BLOCK) {
		if (l1.rx_chan_nr == GSM_L1_CHAN_CCCH && drx_plan() && paging_start(l1.rx_fn, false))
			l1.drx_info.lost++;
		camp_block_gain();
		l1.rx_bursts = 0;
		l1.pdch_stat.cell_lost++;
	}
}

#define NEIGH_SAMPLES 8u /* averaged into one NEIGH_PM_IND per cell */

/* The stock's idle rotation (gsm-l1.md fact 30): every round up to six neighbours once each, the
 * serving cell in every later monitor of the round. */
#define NB_ROUND_FRAMES 204u
#define NB_ROUND_MAX    6u

static void nb_round_start(void) {
	l1.nb_round_left = (uint8_t)(l1.nb_n < NB_ROUND_MAX ? l1.nb_n : NB_ROUND_MAX);
	l1.nb_round_from = l1.frames;
}

unsigned int l1_nb_round_take(void) {
	if (l1.frames - l1.nb_round_from >= NB_ROUND_FRAMES)
		nb_round_start();
	unsigned int n = l1.nb_round_left < L1_NB_PER_FRAME ? l1.nb_round_left : L1_NB_PER_FRAME;

	l1.nb_round_left = (uint8_t)(l1.nb_round_left - n);
	return n;
}

void l1_clear_neighbours(void) {
	l1.nb_n = 0;
	l1.nb_at = 0;
	l1_neighbour_reset();
	memset(l1.monitor, 0, sizeof(l1.monitor));
	/* A previous window can still refer to the same index on a different
	 * frequency. Leave serving and power scan history alone. */
	for (unsigned int i = 0; i < sizeof(l1.hist) / sizeof(l1.hist[0]); i++)
		l1.hist[i].neighbours = false;
}

void l1_set_neighbours(const struct gsm_l1_msg *m) {
	if (m->neigh_pm_req.n > L1_NB_MAX)
		return;
	l1_clear_neighbours();
	l1.nb_n = m->neigh_pm_req.n;
	nb_round_start();
	for (unsigned int i = 0; i < l1.nb_n; i++) {
		uint16_t slot = m->neigh_pm_req.slots[i];

		l1.nb[i].c.arfcn = slot & 1023u;
		l1.nb[i].c.band = (slot >> 10) & 3u;
		l1.nb[i].tn = (slot >> 12) & 7u;
		l1.nb[i].sum = 0;
		l1.nb[i].count = 0;
	}
}

/* The next monitor of a round over the serving cell (serving is 1) and the neighbours. */
static struct gsm_l1_channel round_next(unsigned int serving) {
	unsigned int round = l1.nb_n + serving;
	uint32_t due = l1.frames + 2u;
	unsigned int at = l1.nb_at % round;
	l1.nb_at = (at + 1u) % round;
	uint8_t slot = at < serving ? L1_NB_SERVING : (uint8_t)(at - serving);
	struct gsm_l1_channel c = slot == L1_NB_SERVING ? l1.cell : l1.nb[slot].c;
	l1.monitor[due & 3u] = (struct l1_due_monitor){
	        .due = due, .gain = l1_agc_gain(c), .slot = slot, .valid = true};
	return c;
}

/* EL71 A0BADC94 and A0B1DDD4. The monitor window being prepared runs
 * next frame. Its result is consumed at the following frame start.
 * Each round takes the serving cell, then every neighbour (EL71 A0B1D476). Without the AGC there is
 * no gain for the serving cell's level to move. */
struct gsm_l1_channel l1_dedicated_monitor(bool transmitting) {
	unsigned int serving = l1_agc_on() ? 1u : 0u;
	unsigned int round = l1.nb_n + serving;

	if (!l1.dm || !round || transmitting)
		return l1.dm_carrier;
	if (l1.dm_tch) {
		/* A0C80832 skips 11 and 12 on HR1. Its monitor phase differs
		 * by one frame from the odd-slot full-rate schedule. */
		unsigned int first = (l1.dm_tn & 1u) ? 10u : 23u;
		if (gsm_l1_half_rate(l1.dm_chan_nr))
			first = (l1.dm_chan_nr & 8u) ? 11u : 23u;
		unsigned int pos = l1.fn % 26u;
		if (pos == first || pos == first + 1u)
			return l1.dm_carrier;
	} else {
		unsigned int half = l1.dm_sdcch8 ? 4u : 2u;
		unsigned int shift = 4u * (l1.dm_sub % half) + MF * (l1.dm_sub / half);
		unsigned int pos = (l1.fn % SACCH_MF + SACCH_MF - shift) % SACCH_MF;
		if (l1.dm_sdcch8 ? (pos >= 86u && pos <= 100u) : (pos >= 1u && pos <= 15u))
			return l1.dm_carrier;
	}
	return round_next(serving);
}

/* With the AGC every carrier is measured at its own gain (EL71 A0BB4C9C). */
void l1_dedicated_slots(unsigned int bank, bool transmitting) {
	struct gsm_l1_channel c = l1_dedicated_monitor(transmitting);
	const struct l1_due_monitor *m = &l1.monitor[(l1.frames + 2u) & 3u];

	if (l1_agc_on() && m->valid && m->due == l1.frames + 2u)
		l1_slots_monitor_at(bank, c, m->gain);
	else if (l1_agc_on())
		l1_slots_monitor_at(bank, c, l1_call_gain(c));
	else
		l1_slots_monitor(bank, c);
}

/* The packet channel measures the BCCH carriers of the serving cell and the neighbours in turn, one
 * in every frame (EL71 A0B1D5B4), and reports them every 52-multiframe. */
#define PACKET_REPORT 52u

static struct {
	uint16_t sum, count;
} packet_serving;

void l1_packet_monitor_start(void) {
	packet_serving.sum = packet_serving.count = 0;
}

void l1_packet_slots(unsigned int bank) {
	struct gsm_l1_channel c = round_next(1);

	if (l1_agc_on())
		l1_slots_monitor_at(bank, c, l1.monitor[(l1.frames + 2u) & 3u].gain);
	else
		l1_slots_monitor(bank, c);
}

static void report_neighbours(void) {
	struct gsm_l1_msg ind = {.type = GSM_L1_NEIGH_PM_IND};

	if (packet_serving.count && !l1.dm) {
		ind.neigh_pm_ind.cells[0].c = l1.cell;
		ind.neigh_pm_ind.cells[0].rxlev = (uint8_t)(packet_serving.sum / packet_serving.count);
		ind.neigh_pm_ind.n = 1;
	}
	packet_serving.sum = packet_serving.count = 0;
	for (unsigned int i = 0; i < l1.nb_n; i++) {
		if (!l1.nb[i].count) {
			l1_neighbour_level(i, 0xFF);
			continue;
		}
		struct gsm_l1_neigh *cell = &ind.neigh_pm_ind.cells[ind.neigh_pm_ind.n++];
		cell->c = l1.nb[i].c;
		cell->tn = l1.nb[i].tn;
		cell->rxlev = l1.nb[i].sum / l1.nb[i].count;
		l1_neighbour_level(i, cell->rxlev);
		l1.nb[i].sum = l1.nb[i].count = 0;
		if (ind.neigh_pm_ind.n == GSM_L1_NEIGH_MAX) {
			(void)l1_ring_put(&l1.ind, &ind);
			ind.neigh_pm_ind.n = 0;
		}
	}
	if (ind.neigh_pm_ind.n)
		(void)l1_ring_put(&l1.ind, &ind);
}

/* A monitor of a dedicated channel at its carrier's gain, as its RXLEV. A neighbour's moves that
 * gain; the serving carrier's is only counted, also as a neighbour, and the bursts move the gain
 * (EL71 A0BB4CD8). */
static uint8_t calibrated_monitor(struct gsm_l1_channel c, uint16_t gain, int16_t level) {
	if (c.band != l1.cell.band || c.arfcn != l1.cell.arfcn)
		return l1_agc_measured(c, gain, level);
	struct l1_burst b = {.c = c, .gain = gain, .level = level};

	l1_call_gain_add(&b);
	return l1_agc_rxlev(l1_agc_power(c, gain, level));
}

static void serving_level(int16_t level, uint16_t gain);

void l1_collect_monitor(void) {
	struct l1_due_monitor *h = &l1.monitor[l1.frames & 3u];

	if (!l1.dm && !l1_pdch_moved())
		return;
	if (h->valid && h->due == l1.frames && (h->slot < l1.nb_n || h->slot == L1_NB_SERVING)) {
		int16_t level = l1_dsp_camp_level(0);
		if (h->slot == L1_NB_SERVING) {
			if (level == L1_LEVEL_NONE) {
				/* the DSP was late */
			} else if (l1.dm) {
				(void)calibrated_monitor(l1.cell, h->gain, level);
			} else {
				serving_level(level, h->gain);
				packet_serving.sum += l1.rxlev;
				packet_serving.count++;
			}
		} else if (l1_agc_on() ? level != L1_LEVEL_NONE : level > 0) {
			l1.nb[h->slot].sum += l1_agc_on() ? calibrated_monitor(l1.nb[h->slot].c, h->gain, level) :
			                                    l1_rxlev_of(level);
			l1.nb[h->slot].count++;
		}
	}
	h->valid = false;
	if (l1.dm ? l1_report_period_start(l1.fn) : l1.fn % PACKET_REPORT == 0)
		report_neighbours();
}

/* The serving cell's monitor in a free frame moves the cell's gain at once (EL71 A0BB4D66). A
 * dedicated or packet channel moves its gains itself, between its blocks. */
static void serving_level(int16_t level, uint16_t gain) {
	if (level == L1_LEVEL_NONE)
		return;
	if (!l1_agc_on()) {
		if (level > 0) {
			l1.rxlev = l1_rxlev_of(level);
			l1_afc_serving_level((uint16_t)(2 * level));
		}
		return;
	}
	l1.rxlev = calibrated_monitor(l1.cell, gain, level);
	if (!l1.dm && !l1_pdch_busy())
		l1_call_gain_move();
}

void l1_read_monitors(const struct l1_mon_hist *h) {
	if (h->serving) {
		serving_level(l1_dsp_camp_level(L1_MON_REGION), h->gain[0]);
	} else if (h->neighbours) {
		for (unsigned int k = 0; k < L1_NB_PER_FRAME; k++) {
			unsigned int i = h->nb_slots[k];
			int16_t level = l1_dsp_camp_level(L1_MON_REGION + k);
			struct gsm_l1_msg ind;

			if (i == L1_NB_SERVING) {
				serving_level(level, h->gain[k]);
				continue;
			}
			if (i >= l1.nb_n || level == L1_LEVEL_NONE || (level <= 0 && !l1_agc_on()))
				continue;
			l1.nb[i].sum += l1_agc_on() ? calibrated_monitor(l1.nb[i].c, h->gain[k], level) :
			                              l1_rxlev_of(level);
			if (++l1.nb[i].count < NEIGH_SAMPLES)
				continue;
			memset(&ind, 0, sizeof(ind));
			ind.type = GSM_L1_NEIGH_PM_IND;
			ind.neigh_pm_ind.n = 1;
			ind.neigh_pm_ind.cells[0].c = l1.nb[i].c;
			ind.neigh_pm_ind.cells[0].tn = l1.nb[i].tn;
			ind.neigh_pm_ind.cells[0].rxlev = (uint8_t)(l1.nb[i].sum / l1.nb[i].count);
			l1.nb[i].sum = 0;
			l1.nb[i].count = 0;
			(void)l1_ring_put(&l1.ind, &ind);
		}
	}
}

void l1_tx_conf(uint8_t link_id) {
	struct gsm_l1_msg conf;

	memset(&conf, 0, sizeof(conf));
	conf.type = GSM_L1_DATA_CONF;
	conf.data_conf.chan_nr = l1.dm_chan_nr;
	conf.data_conf.link_id = link_id;
	(void)l1_ring_put(&l1.ind, &conf);
}

static void rach_conf(uint32_t fn, bool combined) {
	struct gsm_l1_msg conf;

	memset(&conf, 0, sizeof(conf));
	conf.type = GSM_L1_RACH_CONF;
	conf.rach_conf.fn = fn;
	conf.rach_conf.ra = l1.rach_ra;
	conf.rach_conf.combined = combined;
	(void)l1_ring_put(&l1.ind, &conf);
}

void l1_cancel_rach(void) {
	struct gsm_l1_msg conf;

	if (!l1.rach_pending)
		return;
	l1.rach_pending = false;
	memset(&conf, 0, sizeof(conf));
	conf.type = GSM_L1_RACH_CONF;
	conf.flags = GSM_L1_F_DROPPED;
	conf.rach_conf.fn = l1.rach_fn;
	(void)l1_ring_put(&l1.ind, &conf);
}

static bool measurement_report(const uint8_t *block) {
	/* After the two SACCH header bytes: SAPI 0 UI, 18 octets, RR MEAS REP. */
	static const uint8_t header[] = {0x01, 0x03, 0x49, 0x06, 0x15};
	return !memcmp(block + 2, header, sizeof(header));
}

void l1_queue_data(const struct gsm_l1_msg *m) {
	if (!l1.dm || m->data_req.chan_nr != l1.dm_chan_nr)
		return;
	struct l1_tx_slot *slot = (m->data_req.link_id & GSM_L1_LINK_SACCH) ? &l1.tx_acch : &l1.tx_dcch;
	l1.old_reports = 0;
	if (slot->fill && !slot->written)
		slot->pending = slot->fill = false; /* layer 2's block takes its place */
	if (slot->pending) {
		/* DCCH may get an acknowledgement followed by an I frame.
		 * SACCH can get SAPI 3 signalling while a measurement report
		 * awaits its turn. Never change words already given to the DSP. */
		if (slot == &l1.tx_acch) {
			/* Keep only the newest unsent reading. Give signalling
			 * the queued position if two requests already arrived. */
			if (slot->queued && measurement_report(slot->next)) {
				memcpy(slot->next, m->data_req.block, GSM_L1_BLOCK_BYTES);
				return;
			}
			if (!slot->queued && !slot->written && measurement_report(slot->block) &&
			    measurement_report(m->data_req.block)) {
				memcpy(slot->block, m->data_req.block, GSM_L1_BLOCK_BYTES);
				return;
			}
		}
		if (!slot->queued) {
			memcpy(slot->next, m->data_req.block, GSM_L1_BLOCK_BYTES);
			slot->queued = true;
		}
		return;
	}
	memcpy(slot->block, m->data_req.block, GSM_L1_BLOCK_BYTES);
	slot->written = false;
	slot->pending = true;
}

/* Layer 3 has a report for every SACCH period. This many without one (9.6 s) and it is dead: the channel falls
 * silent (l1_tx_window() too) and the network releases it. The stock's watchdog restarts the phone then. */
#define FILL_PERIODS 20u

bool l1_layer3_dead(void) {
	return l1.dm && l1.old_reports >= FILL_PERIODS;
}

/* The SACCH sends its last report again, the other channels a fill frame. Nothing before layer 2's
 * first block: the stocks' first is the SABM. */
void l1_fill_uplink(struct l1_tx_slot *slot) {
	if (slot->pending || l1_layer3_dead())
		return;
	l1.old_reports += slot == &l1.tx_acch;
	if (!slot->used)
		return;
	if (slot != &l1.tx_acch)
		l1_fill_frame(slot->block);
	else if (!measurement_report(slot->block)) {
		uint8_t fill[GSM_L1_BLOCK_BYTES];

		l1_fill_frame(fill);
		memcpy(slot->block + 2, fill, sizeof(fill) - 2u); /* behind the SACCH header */
	}
	slot->fill = slot->pending = true;
}

void l1_block_started(struct l1_tx_slot *slot, uint32_t last_fn) {
	slot->written = false;
	slot->used = true;
	slot->unconfirmed = slot->fill;
	slot->fill = false;
	slot->active = true;
	slot->last_fn = last_fn;
	slot->pending = slot->queued;
	if (slot->pending) {
		memcpy(slot->block, slot->next, GSM_L1_BLOCK_BYTES);
		slot->queued = false;
	}
}

/* The slot whose uplink block starts at fn: the frame CCH_TX goes in (gsm-l1.md fact 22). */
static struct l1_tx_slot *block_start_slot(uint32_t fn) {
	if (fn % MF == ul_sdcch(l1.dm_sdcch8, l1.dm_sub))
		return &l1.tx_dcch;
	if (fn % SACCH_MF == ul_sacch(l1.dm_sdcch8, l1.dm_sub))
		return &l1.tx_acch;
	return NULL;
}

static void write_control_block(struct l1_tx_slot *slot) {
	if (slot == &l1.tx_acch)
		l1_tx_sacch_header(slot->block);
	l1_dsp_ul_block(slot->block);
}

static void confirm_blocks(void) {
	if (l1.tx_dcch.active && l1.fn >= l1.tx_dcch.last_fn) {
		l1.tx_dcch.active = false;
		if (!l1.tx_dcch.unconfirmed)
			l1_tx_conf(0);
	}
	if (l1.tx_acch.active && l1.fn >= l1.tx_acch.last_fn) {
		l1.tx_acch.active = false;
		if (!l1.tx_acch.unconfirmed)
			l1_tx_conf(GSM_L1_LINK_SACCH);
	}
}

/*
 * The frame start (tick 0), as the stock's: a block's words go into the shared RAM one frame
 * before its CCH_TX (T-EL71-IDLE 8.3998 s), CCH_TX at the next frame's start (8.4044 s), after
 * the DSP's own frame task has run (it clears the request word there). The DSP's bursts follow in
 * the four frames after the command's. A block queued too late for the words' frame still goes
 * out with the command.
 */
void l1_camp_frame_tx(void) {
	if (!l1.dm)
		return;
	if (l1.dm_tch) {
		/* Only this IRQ drains requests, confirms and submits TCH
		 * blocks. Leave a pending SABM queued until TCH_26 succeeds. */
		if (l1.tch_phase == 2u) {
			confirm_blocks();
			if (!l1.tch_restart)
				uplink_tch();
		}
		return;
	}
	if (!l1.dsp_ready || l1.ho.access)
		return;
	struct l1_tx_slot *ahead = block_start_slot(l1.fn + 2u);
	struct l1_tx_slot *slot = block_start_slot(l1.fn + 1u);

	if (ahead)
		l1_fill_uplink(ahead);
	if (ahead && ahead->pending && !ahead->written) {
		write_control_block(ahead);
		ahead->written = true;
	}
	if (!slot || !slot->pending)
		return;
	if (!slot->written)
		write_control_block(slot);
	slot->written = false;
	/* Refused right behind DM_EST's BB_OFF: the mid-frame step of this frame tries again. */
	if (l1_dsp_cch_tx(l1.dm_tsc, l1.fn + 1u) != 0)
		return;
	l1_block_started(slot, l1.fn + 1u + BLOCK);
}

void l1_camp_frame_start(void) {
	uint32_t next;
	unsigned int t3, c102;

	l1.tx_kind = L1_TX_NONE;
	if (!l1.have_fn || l1.mode != L1_MODE_CAMP)
		return;
	l1_dsp_modulator_band(l1.dm ? l1_assigned_carrier(&l1.dedicated, l1.cell, l1.fn + 1u).band : l1.cell.band);
	l1.dsp_ready = l1_dsp_setup_poll();
	next = l1.fn + 1u;
	t3 = next % MF;
	c102 = next % SACCH_MF;
	drx_wake_up();

	if (!l1.dm_tch)
		confirm_blocks();

	if (l1.rach_pending) {
		/* A frame may pass between the request and this pass (one skipped under load): the
		 * current frame takes the burst if it may, else the request waits for a slot; while
		 * the packet channel holds the DSP, for the first slot after it. */
		if (l1_pdch_busy() || l1.drx_wake || l1.dsp_off) /* its clock comes on first, a frame ahead */
			return;
		if (next > l1.rach_fn && l1_rach_frame_ok(next))
			l1.rach_fn = next;
		if (next == l1.rach_fn) {
			l1_dsp_rach_words(l1.rach_ra, l1.bsic);
			l1.rach_pending = false;
			l1.afc_access = true;
			l1.tx_kind = L1_TX_RACH;
			l1.grant_wait = 1084; /* Layer 23 T3126, five seconds rounded up */
			l1.cbch_selected = false;
			rach_conf(l1.rach_fn, l1.ccch_mode == GSM_L1_CCCH_COMBINED);
		}
		return;
	}
	if (l1.dm_tch)
		return;
	if (!l1.dm || !l1.dsp_ready)
		return;
	unsigned int ul = ul_sdcch(l1.dm_sdcch8, l1.dm_sub);
	unsigned int sacch = ul_sacch(l1.dm_sdcch8, l1.dm_sub);
	struct l1_tx_slot *slot;

	/* EL71 A0C8104E: a handover's access bursts go in the channel's own uplink block. */
	if (l1.ho.access) {
		if (in_block(t3, ul, MF) && l1_handover_access())
			l1.tx_kind = L1_TX_ACCESS;
		return;
	}

	/*
	 * The window published here runs in the frame after `next' (the interrupt is the frame's
	 * own, the bank swaps at its end), so the four frames from the block's start get the
	 * transmit window, and they are the frames of the DSP's bursts: CCH_TX goes at the frame
	 * start of the block's first frame (T-EL71-IDLE 8.4044 s, T3 37) and the DSP encodes and
	 * sends from the next frame on (8.4090-8.4248 s, T3 38-41).
	 */
	if (in_block(t3, ul, MF))
		slot = &l1.tx_dcch;
	else if (in_block(c102, sacch, SACCH_MF))
		slot = &l1.tx_acch;
	else
		return;
	if (slot->active) {
		l1.tx_kind = L1_TX_BLOCK; /* a later burst of the block */
	} else if (slot->pending && (t3 == ul || c102 == sacch)) {
		/* Only at a block's first frame: the DSP sends four bursts from here on. */
		write_control_block(slot);
		if (l1_dsp_cch_tx(l1.dm_tsc, next) != 0)
			return; /* it waits for the channel's next block */
		l1_block_started(slot, next + BLOCK);
		l1.tx_kind = L1_TX_BLOCK;
	}
}


void l1_sched_camp_frame(unsigned int bank) {
	uint32_t next = l1.fn + 1u;
	unsigned int t3 = next % MF, c102 = next % SACCH_MF;
	bool combined = l1.ccch_mode == GSM_L1_CCCH_COMBINED;
	bool pdch = l1.pdch_tn != GSM_L1_PDCH_NONE;
	bool rach = l1.tx_kind == L1_TX_RACH; /* an access burst goes out in the next frame (l1_camp_frame_start) */
	struct l1_mon_hist *hist = &l1.hist[l1.frames % 3u];
	struct l1_win *w = l1_win_begin();
	bool access = l1.tx_kind == L1_TX_ACCESS;
	bool rx = false, tx = false;
	enum l1_blk_class cls = L1_BLK_DED;
	uint8_t chan_nr = 0, link_id = 0;
	unsigned int start = 0, tsc = l1.tsc;

	/* ---- the next frame's receive ----
	 * A dedicated channel takes the frames: the stock reads neither the BCCH nor the CCCH
	 * while it holds one (T-EL71-IDLE 8.38-8.67 s), and the DSP's decoders are to be idle
	 * when the next transmit burst is built at CODON. The packet channel takes them from its
	 * request on (the DSP's packet mode carries it, and the frame runs on its timeslot:
	 * l1_pdch.c's window); the stock reads no CCCH meanwhile either (gsm-l1-dsp.md fact 40). */
	if (l1.dm_tch) {
		l1_tch_frame_step(bank);
		return;
	}
	if (l1_pdch_moved()) {
		l1_pdch_window(bank);
		return;
	}
	if (l1.drx_wake) {
		/* After a sleep (doc/hw/clocks.md fact 39): an empty window, then the RF init. */
		memset(hist, 0, sizeof(*hist));
		if (l1.drx_wake-- == 2u) {
			l1_rf_power(true);
			l1_win_frame(w);
			l1_win_close(w);
			l1_publish(bank, w);
		} else {
			l1_publish_rf_init(bank, false);
		}
		l1.drx_win_fn = next;
		l1.drx_win_empty = false;
		return;
	}
	bool drx = drx_active();
	camp_sync_burst();
	if (!l1.dm)
		camp_burst_level();
	/* Decide before the first burst of the overlapping CCCH block.
	 * A late subscription cannot interrupt a page already in progress. */
	if (t3 == 6)
		l1.cbch_selected = next % 408u < 204u && !l1_cbch_skipped(next, l1.cbch_skip_fn, l1.cbch_skip_pages) &&
		                   l1_cbch_can_preempt(&l1, next) && !rach;
	else if (t3 == 8 && !l1_cbch_can_preempt(&l1, next))
		l1.cbch_selected = false;
	if (l1.dm) {
		tsc = l1.dm_tsc;
		chan_nr = l1.dm_chan_nr;
		if (in_block(t3, dl_sdcch(l1.dm_sdcch8, l1.dm_sub), MF)) {
			rx = true;
			cls = L1_BLK_DED;
			start = dl_sdcch(l1.dm_sdcch8, l1.dm_sub);
		} else if (!l1.ho.access && in_block(c102, dl_sacch(l1.dm_sdcch8, l1.dm_sub), SACCH_MF)) {
			rx = true;
			cls = L1_BLK_SACCH;
			link_id = GSM_L1_LINK_SACCH;
			start = dl_sacch(l1.dm_sdcch8, l1.dm_sub);
		}
	} else if (l1_handover_between()) {
		rx = false;
	} else if (l1.cbch_selected && t3 >= 6 && t3 < 12) {
		rx = t3 >= 8;
		cls = L1_BLK_CBCH;
		chan_nr = GSM_L1_CHAN_CBCH8 | l1.cbch_tn;
		tsc = l1.cbch_tsc;
		start = 8;
	} else if (combined && l1.cbch_enabled && !l1.cbch_tn &&
	           !l1_cbch_skipped(next, l1.cbch_skip_fn, l1.cbch_skip_pages) && l1_cbch_frame(next, 32)) {
		rx = true;
		cls = L1_BLK_CBCH;
		chan_nr = GSM_L1_CHAN_CBCH4;
		tsc = l1.cbch_tsc;
		start = 32;
	} else if (in_block(t3, BCCH_FIRST, MF)) {
		rx = true;
		cls = L1_BLK_BCCH;
		chan_nr = GSM_L1_CHAN_BCCH;
		start = BCCH_FIRST;
	} else if (l1.ccch_mode != GSM_L1_CCCH_NONE && ccch_block(t3, combined) != 0xFFu) {
		rx = true;
		cls = L1_BLK_PCH;
		chan_nr = GSM_L1_CHAN_CCCH;
		start = ccch_block(t3, combined);
	}
	if (l1_pdch_busy())
		rx = false; /* the packet mode starting: the decoder is the channel's */
	if (drx)
		drx_early_block();
	unsigned int pos = 0; /* the next frame's place in its block */

	if (rx)
		pos = cls == L1_BLK_SACCH ? block_pos(c102, start, SACCH_MF) : block_pos(t3, start, MF);
	if (drx && rx) {
		/* The own paging block and the BCCH when due; a block armed goes on to its end. */
		if (pos)
			rx = l1.rx_bursts && l1.rx_fn == next - pos;
		else if (cls == L1_BLK_PCH)
			rx = paging_start(next, l1.page_mode == L1_PAGE_EXTENDED);
		else
			rx = cls == L1_BLK_BCCH && bcch_due(next);
		if (rx && pos == 0 && cls == L1_BLK_PCH)
			l1.drx_info.blocks++;
		else if (rx && pos == 0)
			l1.drx_info.bcch++;
		if (rx && pos == BLOCK - 1u)
			drx_measure();
	}
	if (!drx)
		l1.drx_monitors = 0;
	if (rach) {
		/*
		 * A block starting in the frame of an access burst is left to the air: its CCH_RX, taken at
		 * the same frame task, cost the burst its preparation (traced: the access request right
		 * after a packet channel's release never reached the air, the cell's answer never came, and
		 * the upper layers asked again half a second later). A block in progress keeps its bursts:
		 * no command goes out for it then, and such a burst went out (the one at the start-up).
		 */
		l1.pdch_stat.rach_sent++;
		if (pos == 0 && rx)
			l1.pdch_stat.rach_on_rx++;
		if (pos == 0)
			rx = false;
	}

	(void)l1_cipher_poll();
	l1_read_monitors(hist);
	if (l1.dm)
		dedicated_level();
	poll_dl_block(false);
	l1_rest_dsp();
	memset(hist, 0, sizeof(*hist));

	/* ---- the next frame's transmit: decided at the frame start (l1_camp_frame_start) ---- */
	struct gsm_l1_channel carrier = l1.dm && !rach ? l1.dm_carrier : l1.cell;
	tx = l1.tx_kind == L1_TX_BLOCK || access;
	if (tx || rach)
		l1_slots_transmit(bank, carrier); /* every transmit frame: each bank carries its own slots */

	/*
	 * ---- the window ----
	 * As the stock's idle mode: the BCCH and CCCH frames carry no monitor; the free frames of
	 * each round measure up to six neighbours three at a time, then the serving cell (fact 30).
	 * With a dedicated channel every frame measures the serving cell and the neighbours rest
	 * (T-EL71-IDLE 8.38-8.67 s): the DSP's monitor jobs must be over when the next burst is built
	 * at CODON, or the modulator reads words of the burst before it is written (gsm-l1.md fact 13).
	 */
	/* DRX measures in the frames after a block only. */
	bool mon = !drx || (l1.drx_monitors && !rx);
	if (drx && mon)
		l1.drx_monitors--;
	l1_win_frame(w);
	if (rx) {
		if (pos == 0)
			l1.rx_gain = l1.dm ? l1_call_gain(carrier) : l1_agc_gain(carrier);
		l1_slots_receive(bank, carrier, l1.rx_gain);
		l1_level_window(carrier, l1.rx_gain);
		l1_win_rx(w);
	}
	uint8_t pcl = rach && l1_packet_ra(l1.rach_ra) ? l1.pdch_power : l1.tx_level;
	if ((tx || rach) && l1_tx_window(carrier, pcl))
		l1_win_tx(w, l1_high_band(carrier.band), rach || access ? 0u : l1.dm_ta, !rach && !access);
	else if (rach)
		l1.pdch_stat.rach_blocked++;
	bool free_frame = !rx && !tx && !rach && mon; /* DRX: only in the frames after a block */
	unsigned int nbs = free_frame && !l1.dm && !pdch && l1.nb_n ? l1_nb_round_take() : 0;

	if (l1.dm || pdch || (free_frame && nbs == 0)) {
		if (l1.dm)
			l1_dedicated_slots(bank, tx || rach || pdch);
		else
			hist->gain[0] = l1_slots_monitor(bank, carrier);
		l1_win_monitor(w);
		hist->serving = !l1.dm;
	} else if (nbs) {
		for (unsigned int k = 0; k < L1_NB_PER_FRAME; k++) {
			unsigned int i = l1.nb_at % l1.nb_n;

			/* A slot past the round's share measures the serving cell, as the stock's do. */
			hist->nb_slots[k] = k < nbs ? (uint8_t)i : L1_NB_SERVING;
			hist->gain[k] = l1_slots_neighbour(bank, k, k < nbs ? l1.nb[i].c : carrier);
			l1_win_neighbour(w, k);
			if (k < nbs)
				l1.nb_at++;
		}
		hist->neighbours = true;
	}
	l1_win_close(w);
	/* The DSP works the monitor results over at its frame interrupt, and with a transmit block
	 * coming that work costs the frame its burst preparation (traced on the packet channel: the
	 * fourth burst of the block went out empty). The stock leaves the index at 0xffff once it
	 * holds a dedicated channel (T-EL71-IDLE: word 0xBF is 0xffff through its SDCCH): the
	 * monitor's result comes in the first slot then. The packet channel does the same
	 * (l1_pdch_window(): its level is read from its blocks). */
	if (l1.dm || hist->serving || hist->neighbours)
		l1_dsp_mon_index((l1.dm || pdch) ? UINT16_MAX : L1_MON_REGION);

	/* ---- the DSP's receive, before the block's first burst ---- */
	if (rx && pos == 0 && l1.rx_bursts == 0 && l1.dsp_ready) {
		/* The DSP takes a new receive only once the block before is read: a block that
		 * follows another back to back is left to the air when the DSP is late. */
		if (l1_dsp_cch_rx(tsc, cls, next) != 0) {
			l1.pdch_stat.cell_refused++;
		} else {
			l1.pdch_stat.cell_armed++;
			if (cls == L1_BLK_CBCH && l1.cbch_tn) {
				l1.cbch_shift = 1250u * l1.cbch_tn;
				l1_frame_shift(L1HW_TPU_FRAME_TICKS + l1.cbch_shift);
			}
		}
		l1hw_dsp_flags_clear(0x0002u);
		l1.rx_carrier = carrier;
		l1.rx_chan_nr = chan_nr;
		l1.rx_link_id = link_id;
		l1.rx_fn = next;
		l1.rx_bursts = BLOCK;
		if (cls == L1_BLK_BCCH)
			l1.drx_bcch_fn = next;
	}

	l1.drx_win_fn = next;
	l1.drx_win_empty = !rx && !tx && !rach && !hist->serving && !hist->neighbours;
	l1_publish(bank, w);
	/* This frame's windows are over at the mid-frame interrupt (L1_MID_FRAME_TICKS). */
	if (drx_rest() > DRX_WAKE)
		l1_rf_power(false);
}
