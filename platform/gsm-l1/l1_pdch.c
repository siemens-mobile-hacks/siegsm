/* SPDX-License-Identifier: MIT */
/*
 * The packet data channel (platform/gsm_l1.h PDCH_*): the serving cell's timeslot carries GPRS
 * blocks, four frames each, back to back but for the idle frame of every thirteen. As the stock
 * runs it (gsm-l1-dsp.md facts 38-43), the DSP carries the channel from one PDCH command: it
 * receives and decodes every block into its downlink record, and sends the block of its uplink
 * record when the record is set for it (a data block only when the block before granted it the
 * USF it was started with). The TPU frame runs on the timeslot meanwhile, as for a traffic
 * channel, so the windows keep timeslot 0's places: the receive and the monitor in every frame,
 * the transmit in the four frames of a block sent. Layer 1 moves the blocks between the upper
 * layers and the records.
 *
 * The timing (frames are the air's; l1.fn at the frame interrupt):
 *   S       the frame start before a block's first frame: BB_OFF went before, then PDCH, with
 *           words 2-4 naming S+1, and the frame moved onto the timeslot
 *   B..B+3  a downlink block's four bursts
 *   B+4     the frame start: its record is read and reported (DL_LAG); the poll it carries is
 *           for B+13, whose RTS_IND goes at the mid-frame step of B+4 (RTS_LEAD)
 *   U-2     the frame start: the uplink record of the block at U is written, or cleared
 *           (UL_LEAD); the DSP sends it at U..U+3
 *   U+5     the frame start: the block is confirmed
 * The upper layers name the block with the USF of the last block received; they answer with a
 * data block when that USF is theirs, and with a control block whenever the network polled for
 * one there: an acknowledgement in access bursts is one or two octets instead of a block (fact 62).
 * The DSP gets the assigned USF at configuration (8 for single-block or downlink
 * only), and again between two blocks when that assignment changes (fact 39).
 */
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_internal.h"
#include "l1_level.h"
#include "l1_pktqual.h"

#define BLOCK 4u
#define RTS_LEAD 9u /* frames between an RTS_IND's step and the block it names */
#define TX_SLOTS L1_PDCH_TX_SLOTS
#define DL_LAG   4u /* frames from a block's first to the frame start its record is read at */
#define UL_LEAD  2u /* frames from the frame start an uplink record is written at to its block */
#define RELEASE_MAX_FRAMES 30u
#define TS_TICKS 1250u

enum l1_pdch_phase {
	PHASE_OFF,     /* no channel */
	PHASE_STOP,    /* BB_OFF to go: the camp's receive ends, or the channel's start */
	PHASE_START,   /* the PDCH command to go */
	PHASE_ON,
	PHASE_RELEASE, /* the uplink still going out, then BB_OFF */
	PHASE_BACK,    /* BB_OFF sent: the frame goes back onto timeslot 0 */
};

/* No XRAM claim: the packet mode leaves the host's other DSP users' XRAM alone
 * (doc/hw/dsp-memory-map.md fact 27). Its records are in the shared words the host's DSP code stages
 * in, though (fact 28): those are claimed from before the PDCH command's words are written until
 * the DSP has taken the BB_OFF. Not in l1, which the start clears. */
static bool staging_claimed;
static struct l1_pktqual quality;  /* the frame interrupt's; gsm_l1_pdch_quality() reads its value whole */
static volatile bool quality_read; /* the mean starts anew */
static struct l1_interf interf; /* as quality */
static struct gsm_l1_assignment interf_channel; /* what it was measured on, and until when */
static uint32_t interf_frame;
static uint16_t interf_gain;
static bool interf_gain_set;
static bool staging_release_due; /* the reset sent a BB_OFF: released once the DSP took it */
/* A frame of interference monitors under way. */
static struct {
	bool on;
	uint32_t frame; /* the interrupt its window was published at (l1.frames) */
	struct gsm_l1_channel c;
	uint16_t gain;
	uint8_t first; /* the word of its first result, 0: none came */
} interf_window;
static bool moved; /* the TPU frame runs on the timeslot */
/* A channel asked for that isn't the phone's yet: on the timeslot in use from start_fn on, on another
 * one as soon as the frame has gone back. */
static struct {
	bool on;
	struct gsm_l1_assignment assignment;
	uint8_t tn, tsc, ul, usf, ul_ref;
	uint32_t start_fn;
} again;
static struct gsm_l1_pdch_param later; /* its advance, index and power, while later.starts */
static uint8_t dsp_tsc;                /* the training sequence of the last PDCH command */

static void pdch_staging(bool claim) {
	staging_release_due = false;
	if (claim == staging_claimed)
		return;
	staging_claimed = claim;
	if (claim)
		l1hw_dsp_staging_claim();
	else
		l1hw_dsp_staging_release();
}

void l1_pdch_staging_release(void) {
	pdch_staging(false);
}

/* Off, with nothing received or pending (l1_sched.c at the start and back in idle). A DSP still
 * in the mode is stopped as the stock does (BB_OFF). */
void l1_pdch_reset(void) {
	bool bb_off = l1.pdch_phase == PHASE_ON || l1.pdch_phase == PHASE_RELEASE;

	if (bb_off)
		(void)l1_dsp_send(L1_CMD_BB_OFF, NULL, 0);
	if (bb_off && staging_claimed)
		staging_release_due = true;
	else
		pdch_staging(false);
	if (moved) {
		l1_frame_shift(L1HW_TPU_FRAME_TICKS + TS_TICKS * (8u - l1.pdch_tn));
		l1.fn++;
		moved = false;
		l1_neighbour_stop();
	}
	again.on = false;
	later.starts = false;
	l1_pktqual_reset(&quality);
	interf_window.on = false;
	l1.pdch_tn = GSM_L1_PDCH_NONE;
	l1.pdch_ul = false;
	l1.pdch_phase = PHASE_OFF;
	l1.pdch_cmd_frames = 0;
	l1.pdch_dsp_usf = L1_PDCH_NO_USF;
	l1.pdch_new_usf = L1_PDCH_NO_USF;
	l1.pdch_ul_fn = 0;
	l1.pdch_candidate = 0;
	l1.pdch_rts_fn = 0;
	l1.pdch_usf = L1_PDCH_NO_USF;
	l1.pdch_ul_ref = 0;
	l1.pdch_release_frames = 0;
	for (unsigned int i = 0; i < TX_SLOTS; i++) {
		l1.pdch_tx[i].slot.pending = false;
		l1.pdch_tx[i].slot.active = false;
	}
}

bool l1_pdch_busy(void) {
	return l1.pdch_phase != PHASE_OFF;
}

bool l1_pdch_moved(void) {
	return moved;
}

static bool restart_due(void) {
	return l1.pdch_new_usf != l1.pdch_dsp_usf || l1.pdch_tsc != dsp_tsc;
}

bool l1_pdch_steady(void) {
	return moved && l1.pdch_phase == PHASE_ON && l1.pdch_cmd_frames == 0 && !again.on && !restart_due();
}

bool l1_pdch_block_start(uint32_t fn) {
	unsigned int pos = fn % L1_PDCH_PERIOD;

	return pos < L1_PDCH_PERIOD - 1u && pos % BLOCK == 0u; /* the frame at 12 is idle */
}

/* The block start at or before fn. */
static uint32_t block_of(uint32_t fn) {
	while (!l1_pdch_block_start(fn))
		fn--;
	return fn;
}

static bool is_access(uint8_t len) {
	return len && len <= GSM_L1_PDCH_ACCESS_MAX;
}

/* 44.060's control MAC header, payload type 1, or an acknowledgement in access bursts. */
static bool is_control(const struct l1_pdch_slot *slot) {
	return is_access(slot->len) || (slot->block[0] & 0xC0u) == 0x40u;
}

/* The DSP's answer to the last command: taken (-ID) at its next frame task, or refused. */
static bool command_done(void) {
	if (l1.pdch_cmd_frames == 0)
		return true;
	if (l1_dsp_pending()) {
		if (++l1.pdch_cmd_frames < 4u)
			return false;
		l1hw_dsp_flags_clear(0x0001u);
		l1.pdch_stat.rejected++;
	} else if (l1_dsp_reply() != 0) {
		l1.pdch_stat.rejected++;
	}
	l1.pdch_cmd_frames = 0;
	return true;
}

static bool send(uint16_t id) {
	if (!l1.dsp_ready || l1_dsp_pending() || l1_dsp_send(id, NULL, 0) != 0) {
		l1.pdch_stat.arm_refused++;
		return false;
	}
	l1.pdch_cmd_frames = 1;
	return true;
}

/* The PDCH command at the frame start before a block's first frame, which words 2-4 name: the DSP
 * takes the command at that frame's task (as CCH_TX, l1_dsp_cch_tx()) and counts the blocks from
 * there. The stock's went the same way (fact 39: FN mod 104 of 82, a block start). */
static void start(void) {
	unsigned int tsc = l1.pdch_tsc == 0xFFu ? l1.tsc : l1.pdch_tsc; /* 0xFF: the serving cell's */
	uint32_t first = l1.fn + 1u;

	if (!l1_pdch_block_start(first))
		return;
	if (!l1.dsp_ready || l1_dsp_pending()) {
		l1.pdch_stat.arm_setup++;
		return;
	}
	/* A FLAC command sent before the claim may still write the words: the next block start. */
	pdch_staging(true);
	if (l1hw_dsp_staging_busy()) {
		l1.pdch_stat.arm_setup++;
		return;
	}
	if (l1_dsp_pdch(tsc, l1.pdch_new_usf, first) != 0) {
		l1.pdch_stat.arm_refused++;
		return;
	}
	l1.pdch_cmd_frames = 1;
	l1.pdch_dsp_usf = l1.pdch_new_usf;
	dsp_tsc = l1.pdch_tsc;
	l1.pdch_stat.armed++;
	l1.pdch_phase = PHASE_ON;
	if (moved)
		return;
	/* The frame starting now runs to the end of its timeslot: the next interrupt is the
	 * timeslot's frame, and the windows keep timeslot 0's places (as the stock's, fact 40). */
	l1_frame_shift(L1HW_TPU_FRAME_TICKS + TS_TICKS * l1.pdch_tn);
	moved = true;
	l1_packet_monitor_start();
	l1.pdch_on_fn = first;
}

/* The levels of the block being received, taken burst by burst at the mid-frame step. */
static struct {
	uint32_t fn;
	uint8_t n;
	struct l1_burst burst[BLOCK];
} levels;

static void burst_level(void) {
	uint32_t first = block_of(l1.fn);
	struct l1_burst b;

	if (!l1_level_take(&b) || l1.fn - first >= BLOCK)
		return;
	if (levels.fn != first) {
		levels.fn = first;
		levels.n = 0;
	}
	if (levels.n < BLOCK)
		levels.burst[levels.n++] = b;
}

static bool same_channel(const struct gsm_l1_assignment *a, const struct gsm_l1_assignment *b) {
	return a->fixed == b->fixed && a->count == b->count && a->hsn == b->hsn && a->maio == b->maio &&
	       a->carrier.band == b->carrier.band && a->carrier.arfcn == b->carrier.arfcn &&
	       !memcmp(a->ma, b->ma, a->count * sizeof(a->ma[0]));
}

/* The channel starts or changes. The interference goes on from the last transfer on the same
 * carriers and timeslot while it is recent (EL71 A0D8FFF4), with the cell's N_AVG_I now. */
static void interference_start(void) {
	unsigned int n_avg = l1_tx_pdch_n_avg_i();

	if (interf.n && interf.tn == l1.pdch_tn && interf.n_avg == n_avg &&
	    same_channel(&interf_channel, &l1.packet) && l1.frames - interf_frame <= l1_interf_age(n_avg))
		return;
	interf_window.on = false;
	l1_interf_reset(&interf, l1.pdch_tn, n_avg);
	interf_channel = l1.packet;
	interf_frame = l1.frames;
	interf_gain_set = false;
}

/*
 * The PTCCH's frame, when it has no burst for this phone, and the idle frame of a 26-multiframe, when
 * the search for neighbours leaves it, measure the interference (EL71 A0BAF732, A0BAF70C, A0B1BF04,
 * FW89's doc/hw/gsm-l1.md): never the BCCH carrier's, whose timeslots are all sent.
 */
static bool interference_frame(uint32_t next, struct gsm_l1_channel c) {
	unsigned int pos = next % 26u;

	return (pos == 12u || pos == 25u) && l1.pdch_phase == PHASE_ON && l1_agc_on() &&
	       (c.band != l1.cell.band || c.arfcn != l1.cell.arfcn);
}

static void interference_window(unsigned int bank, struct l1_win *w, struct gsm_l1_channel c) {
	if (interf.n_avg != l1_tx_pdch_n_avg_i())
		l1_interf_reset(&interf, l1.pdch_tn, l1_tx_pdch_n_avg_i());
	if (!interf_gain_set)
		interf_gain = l1_call_gain(c);
	interf_gain_set = true;
	interf_window.on = true;
	interf_window.frame = l1.frames;
	interf_window.c = c;
	interf_window.gain = interf_gain;
	interf_window.first = 0;
	l1_slots_monitor_at(bank, c, interf_gain);
	l1_win_interference(w);
}

/*
 * The results are in five words from 1 on, all in by the second interrupt after the window's. The
 * serving monitor of the frame before is among them, in the first word, when the DSP hadn't got to it
 * by the time the index was set: the index one interrupt after the window's tells.
 */
static void interference_read(void) {
	uint16_t power[L1_INTERF_SLOTS];
	int32_t sum = 0;
	unsigned int n = 0;

	if (!interf_window.on)
		return;
	if (l1.frames - interf_window.frame == 1u) {
		unsigned int next = l1_dsp_mon_next();

		interf_window.first = next == 1u + L1_INTERF_SLOTS ? 1u : next == 1u || next == 2u ? (uint8_t)next : 0;
		return;
	}
	interf_window.on = false;
	if (l1.frames - interf_window.frame != 2u || !interf_window.first)
		return;
	for (unsigned int i = 0; i < L1_INTERF_SLOTS; i++) {
		int16_t level = l1_dsp_camp_level(interf_window.first + i);

		if (level == L1_LEVEL_NONE)
			return;
		if (i < interf.n) {
			sum += level;
			n++;
		}
		power[i] = l1_agc_power(interf_window.c, interf_window.gain, level);
	}
	interf_gain = l1_agc_moved(interf_window.c, interf_window.gain, (int16_t)(sum / (int32_t)n));
	interf_frame = l1.frames;
	(void)l1_interf_frame(&interf, power);
}

void gsm_l1_pdch_quality(struct gsm_l1_pdch_quality *q) {
	uint8_t c = l1_tx_pdch_c();

	q->c_value = c != 0xFFu ? c : l1.rxlev;
	for (unsigned int i = 0; i < 8; i++)
		q->i_level[i] = l1_interf_level(&interf, i, q->c_value);
	q->sign_var = quality.sign_var;
	quality_read = true;
}

static void block_variance(void) {
	uint16_t level[BLOCK];
	unsigned int bcch = 0;

	for (unsigned int i = 0; i < BLOCK; i++) {
		const struct l1_burst *b = &levels.burst[i];

		level[i] = b->power;
		if (b->c.arfcn == l1.cell.arfcn && b->c.band == l1.cell.band)
			bcch |= 1u << i;
	}
	if (quality_read) {
		quality_read = false;
		l1_pktqual_restart(&quality);
	}
	l1_pktqual_block(&quality, level, bcch);
}

/* A block the DSP decoded was sent, so its bursts say something about the carrier. */
static void block_level(uint32_t fn) {
	uint32_t sum = 0;

	if (!levels.n || levels.fn != fn)
		return;
	for (unsigned int i = 0; i < levels.n; i++) {
		l1_call_gain_add(&levels.burst[i]);
		sum += levels.burst[i].power;
	}
	l1.pdch_rxlev = l1_agc_rxlev((int32_t)(sum / levels.n));
	if (levels.n == BLOCK) {
		l1_tx_pdch_block_level(levels.burst);
		block_variance();
	}
	levels.n = 0;
}

/* The block the DSP decoded last, reported as the one whose fourth burst came DL_LAG frames
 * before. */
static void downlink(void) {
	struct gsm_l1_msg ind;
	bool good, data;
	uint32_t fn = block_of(l1.fn - DL_LAG);
	int16_t level;

	memset(&ind, 0, sizeof(ind));
	if (!l1_dsp_pdch_dl(ind.pdch_dl.block, &ind.pdch_dl.len, &good, &data, &ind.pdch_dl.num_biterr))
		return;
	if (fn < l1.pdch_on_fn)
		return;
	if (!data || !good) {
		l1.pdch_stat.lost++;
		/* L1CTL has no packet CRC field. Discard both the payload and grant. */
		l1.pdch_usf = L1_PDCH_NO_USF;
		return;
	}
	l1.pdch_stat.read++;
	l1.pdch_stat.last_fn = fn;
	l1.pdch_stat.read_offset = l1.fn - fn;
	ind.type = GSM_L1_PDCH_DL_IND;
	ind.pdch_dl.tn = l1.pdch_tn;
	ind.pdch_dl.fn = fn % GSM_L1_HYPERFRAME;
	ind.pdch_dl.usf = ind.pdch_dl.block[0] & 7u; /* the first octet's last bits (44.060) */
	ind.pdch_dl.fire_crc = GSM_L1_CRC_OK;
	if (l1_agc_on()) {
		block_level(fn);
	} else {
		level = (int16_t)l1hw_dsp_shared_get(L1_W_BURST_LEVEL);
		if (level > 0)
			l1.pdch_rxlev = l1_rxlev_of(level);
	}
	ind.pdch_dl.rx_level = l1.pdch_rxlev;
	(void)l1_ring_put(&l1.ind, &ind);
	l1.pdch_usf = ind.pdch_dl.usf;
	l1.block_read = true;
}

/*
 * The block for the uplink record of the block at u: the control block asked for at u first, then
 * the oldest data block of u or before. Data blocks asked for later stay; those not taken by their
 * block go at a later one (the network takes a data block in any block it grants).
 */
static int pick(uint32_t u) {
	int best = -1;

	for (unsigned int i = 0; i < TX_SLOTS; i++) {
		const struct l1_pdch_slot *slot = &l1.pdch_tx[i].slot;
		uint32_t fn = l1.pdch_tx[i].fn;

		if (!slot->pending || (int32_t)(fn - u) > 0)
			continue;
		if (best < 0) {
			best = (int)i;
			continue;
		}
		bool c = is_control(slot), cb = is_control(&l1.pdch_tx[best].slot);

		if ((c && !cb) || (c == cb && (int32_t)(fn - l1.pdch_tx[best].fn) < 0))
			best = (int)i;
	}
	return best;
}

static void finish(unsigned int i) {
	struct l1_pdch_slot *slot = &l1.pdch_tx[i].slot;
	struct gsm_l1_msg conf;

	memset(&conf, 0, sizeof(conf));
	conf.type = GSM_L1_PDCH_UL_CONF;
	conf.pdch_conf.tn = l1.pdch_tn;
	/* The frame the upper layers named, not the one sent at: they match a control
	 * block's confirmation against it (libosmo-gprs frees the TBF on it). */
	conf.pdch_conf.fn = l1.pdch_tx[i].req_fn;
	conf.pdch_conf.len = slot->len;
	memcpy(conf.pdch_conf.block, slot->block, slot->len);
	slot->pending = slot->active = false;
	(void)l1_ring_put(&l1.ind, &conf);
}

static void confirm(void) {
	for (unsigned int i = 0; i < TX_SLOTS; i++)
		if (l1.pdch_tx[i].slot.active && l1.fn > l1.pdch_tx[i].fn + BLOCK)
			finish(i);
}

/* A poll reserves its own block only (TS 44.060): an answer that missed the record of its block is
 * dropped, as the stock does (EL71 A0A6D508). */
static void drop_late_control(uint32_t u) {
	for (unsigned int i = 0; i < TX_SLOTS; i++) {
		const struct l1_pdch_slot *slot = &l1.pdch_tx[i].slot;

		if (slot->pending && is_control(slot) && (int32_t)(l1.pdch_tx[i].fn - u) < 0)
			finish(i);
	}
}

static void activate(unsigned i, uint32_t u) {
	l1.pdch_tx[i].slot.pending = false;
	l1.pdch_tx[i].slot.active = true;
	l1.pdch_tx[i].fn = u;
	l1.pdch_ul_fn = u;
	l1.pdch_stat.tx++;
}

/* EL71 A0BAFACC and A0BAFDF2. A staged data record stays at the
 * head of the queue until the DSP enables its uplink channel. */
static void select_candidate(void) {
	if (!l1.pdch_candidate)
		return;
	if (l1_dsp_pdch_ul_selected())
		activate(l1.pdch_candidate - 1u, l1.fn + UL_LEAD);
	l1.pdch_candidate = 0;
}

/* The uplink record of the block UL_LEAD frames on, at every block start: set or cleared. */
static void uplink(bool release) {
	uint32_t u = l1.fn + UL_LEAD;
	int i;

	if (!l1_pdch_block_start(u) || u < l1.pdch_on_fn)
		return;
	drop_late_control(u);
	i = pick(u);
	/* A grant counts for the channel it was received on, so a new one's first block carries no data. */
	bool granted = !release && l1.pdch_dsp_usf != L1_PDCH_NO_USF && !restart_due() &&
	               !(again.on && !l1_pdch_wait_slot(u, again.start_fn));
	if (i >= 0 && !granted && !is_control(&l1.pdch_tx[i].slot))
		i = -1;
	if (i < 0) {
		l1_dsp_pdch_ul(NULL, 0, false);
		return;
	}
	struct l1_pdch_slot *slot = &l1.pdch_tx[i].slot;

	l1_dsp_pdch_ul(slot->block, slot->len, is_control(slot));
	if (is_control(slot)) {
		activate(i, u);
		l1.pdch_stat.tx_control++;
	} else {
		l1.pdch_stat.tx_staged++;
		l1.pdch_candidate = i + 1;
		if (u % L1_PDCH_PERIOD == 0)
			select_candidate(); /* A0BAFD58 after the idle frame */
	}
}

static bool uplink_busy(void) {
	for (unsigned int i = 0; i < TX_SLOTS; i++) {
		const struct l1_pdch_slot *slot = &l1.pdch_tx[i].slot;

		if (slot->active || (slot->pending && is_control(slot)))
			return true;
	}
	return false;
}

/*
 * The frame start: the DSP's mode started (BB_OFF first, as the stock leaves the camp's receive
 * for it, then PDCH; again when the assigned USF changes), the downlink record read, the uplink
 * record written, the blocks sent confirmed; released, the uplink still going out ends (a control
 * block still waiting goes: the final PACKET DOWNLINK ACK/NACK, asked for just before the upper
 * layers let the channel go), then BB_OFF.
 */
void l1_pdch_frame_any(void) {
	if (staging_release_due && !l1_dsp_pending())
		pdch_staging(false);
}

/* EL71 A0B18984. A bad block or a value past 63 is waited out: the next block has all advances again. */
static void continuous_advance(void) {
	uint8_t octet;

	if (l1.pdch_phase != PHASE_ON || !l1_ptcch_block_due(&l1.ptcch, l1.fn) ||
	    !l1_dsp_ptcch_octet(l1.ptcch.index, &octet) || !l1_ptcch_answer(&l1.ptcch, octet))
		return;
	l1.pdch_ta = octet & 0x7Fu;
	l1.pdch_ta_valid = true;
	l1.pdch_stat.ptcch_ta++;
}

/* A data block belongs to its uplink allocation: of those waiting, the ones for frames before fn go.
 * Polled control responses and confirmations already on the air stay. */
static void retire_data(uint32_t fn) {
	for (unsigned i = 0; i < TX_SLOTS; i++) {
		struct l1_pdch_slot *slot = &l1.pdch_tx[i].slot;

		if (!is_control(slot) && (int32_t)(l1.pdch_tx[i].fn - fn) < 0)
			slot->pending = false;
	}
}

static void set_param(const struct gsm_l1_pdch_param *p) {
	l1_tx_pdch_param(p->tx_power, p->timing_advance);
	if (p->has_ptcch)
		l1_ptcch_set(&l1.ptcch, p->ptcch.index, p->ptcch.tn, p->ptcch.wide);
	if (p->has_power)
		l1_tx_pdch_power(&p->power);
}

/* The change on the timeslot in use, at the frame interrupt before its first block: the windows
 * published from here on are the new channel's. */
static void change_channel(void) {
	uint32_t next = l1.fn + 1u;

	if (again.on && again.tn == l1.pdch_tn && l1.pdch_phase != PHASE_RELEASE && l1.pdch_phase != PHASE_BACK &&
	    !l1_pdch_wait_slot(next, again.start_fn) && (l1.pdch_phase != PHASE_ON || l1_pdch_block_start(next))) {
		bool carriers = !same_channel(&l1.packet, &again.assignment);

		again.on = false;
		l1.packet = again.assignment;
		l1.pdch_tsc = again.tsc;
		l1.pdch_ul = again.ul != 0;
		l1.pdch_new_usf = again.usf;
		l1.pdch_ul_ref = again.ul_ref;
		l1.pdch_usf = L1_PDCH_NO_USF;
		retire_data(next);
		interference_start();
		if (carriers)
			l1_call_gain_start(l1_assigned_carrier(&l1.packet, l1.cell, next));
	}
	if (later.starts && !again.on && !l1_pdch_wait_slot(next, later.start_fn)) {
		later.starts = false;
		set_param(&later);
	}
}

void l1_pdch_frame_start(void) {
	/* A missed mid-frame interrupt must leave the candidate pending. */
	l1.pdch_candidate = 0;
	if (l1.pdch_phase == PHASE_OFF)
		return;
	change_channel();
	continuous_advance();
	if (!command_done())
		return;
	/* The assignment poll is acknowledged on the original PACCH. Drain
	 * that control block before retiming the TPU for the allocated slot. */
	if (l1.pdch_phase == PHASE_ON && again.on && again.tn != l1.pdch_tn &&
	    !l1_pdch_wait_slot(l1.fn + RTS_LEAD, again.start_fn)) {
		l1.pdch_phase = PHASE_RELEASE;
		l1.pdch_release_frames = 0;
		l1.pdch_ul = false;
	}
	switch (l1.pdch_phase) {
	case PHASE_STOP:
		if (l1.rx_bursts == 0 && send(L1_CMD_BB_OFF))
			l1.pdch_phase = PHASE_START;
		break;
	case PHASE_START:
		start();
		break;
	case PHASE_ON:
		downlink();
		confirm();
		if (restart_due() && l1_pdch_block_start(l1.fn + 1u)) {
			/* Restart between blocks. The record of a polled control block stays and goes
			 * out in its block (EL71 A0A6DC50, A0BAF468); data from the superseded
			 * allocation is never retried. */
			bool control = false;

			for (unsigned int i = 0; i < TX_SLOTS; i++) {
				struct l1_pdch_slot *slot = &l1.pdch_tx[i].slot;

				if (!slot->active || l1.pdch_tx[i].fn != l1.fn + 1u)
					continue;
				if (is_control(slot))
					control = true;
				else
					slot->active = false;
			}
			if (!control)
				l1_dsp_pdch_ul(NULL, 0, false);
			start();
			break;
		}
		uplink(false);
		break;
	case PHASE_RELEASE:
		downlink();
		confirm();
		uplink(true);
		if ((uplink_busy() && ++l1.pdch_release_frames < RELEASE_MAX_FRAMES) || !send(L1_CMD_BB_OFF))
			break;
		l1.pdch_phase = PHASE_BACK;
		break;
	case PHASE_BACK: {
		/* The frame runs on to timeslot 0 of the frame after the next, which the next interrupt
		 * starts: that frame is the one skipped (l1_pdch_reset). */
		bool resume = again.on, starts = later.starts;
		l1_pdch_reset();
		if (resume) {
			later.starts = starts;
			l1.packet = again.assignment;
			l1.pdch_tn = again.tn;
			l1.pdch_tsc = again.tsc;
			l1.pdch_ul = again.ul != 0;
			l1.pdch_new_usf = again.usf;
			l1.pdch_ul_ref = again.ul_ref;
			interference_start();
			l1.pdch_phase = PHASE_STOP;
			l1_call_gain_start(l1_assigned_carrier(&l1.packet, l1.cell, l1.fn + 1u));
		}
		break;
	}
	default:
		break;
	}
}

/*
 * The request to transmit the block at fn (an uplink TBF runs): every block start is named
 * once, at the step RTS_LEAD frames before it, which leaves the upper layers that long to answer
 * (they take a frame or two; the console must not slow them, l1.c), with the USF of the last
 * block received.
 */
static void request_to_transmit(uint32_t fn) {
	struct gsm_l1_msg rts;

	l1.pdch_rts_fn = fn;
	memset(&rts, 0, sizeof(rts));
	rts.type = GSM_L1_PDCH_RTS_IND;
	rts.pdch_rts.tn = l1.pdch_tn;
	rts.pdch_rts.fn = fn % GSM_L1_HYPERFRAME;
	rts.pdch_rts.usf = l1.pdch_usf;
	l1.pdch_stat.rts++;
	(void)l1_ring_put(&l1.ind, &rts);
}

/* The mid-frame step (next: the frame published now). */
void l1_pdch_frame_step(uint32_t next) {
	uint32_t from = l1.fn + RTS_LEAD;

	(void)next;
	select_candidate(); /* A0BAFCC0 schedules the mask read at tick 8000 */
	/* The frame before was short: its block may have come too late for the frame start. */
	if (l1_neighbour_idle() && l1.pdch_phase == PHASE_ON)
		downlink();
	if (l1.pdch_phase != PHASE_ON || !l1.pdch_ul)
		return;
	if (l1_pdch_block_start(from) && from > l1.pdch_rts_fn && from >= l1.pdch_on_fn)
		request_to_transmit(from);
}

/* EL71 list 0x10E (A0B188F8, A0B18932): the PTCCH's access burst has the advance 0, for the network to
 * measure it, and the power of the blocks. */
static void ptcch_window(unsigned int bank, struct l1_win *w, struct l1_ptcch_frame f) {
	struct gsm_l1_channel c = l1.pdch_carrier;

	if (f.rx) {
		uint16_t gain = l1_call_gain(c);

		if (f.first)
			l1_dsp_ptcch_clear();
		l1_slots_receive(bank, c, gain);
		l1_level_window(c, gain);
		l1_win_rx(w);
	}
	if (f.tx && l1_tx_window(c, l1_tx_pdch_pcl(c.band, l1.pdch_tn))) {
		l1_dsp_ptcch_burst(l1.bsic, l1.ptcch.wide);
		l1_slots_transmit(bank, c);
		l1_win_tx(w, l1_high_band(c.band), 0, false);
		l1.pdch_stat.ptcch_tx++;
	}
}

/*
 * The window of the frame published now, while the frame runs on the timeslot: the receive and
 * a monitor in every frame (the DSP takes the bursts of its blocks), the transmit
 * in the four frames of a block whose record is set. Ending, the window is empty.
 */
void l1_pdch_window(unsigned int bank) {
	uint32_t next = l1.fn + 1u;
	struct l1_mon_hist *hist = &l1.hist[l1.frames % 3u];
	struct l1_win *w = l1_win_begin();
	bool on = l1.pdch_phase != PHASE_BACK;
	const struct l1_pdch_slot *tx = NULL;
	bool tx_first = false;

	l1_pdch_frame_step(next);
	(void)l1_cipher_poll();
	l1_read_monitors(hist);
	memset(hist, 0, sizeof(*hist));
	interference_read();
	if (!l1_neighbour_idle()) /* another cell's burst */
		l1_sync_burst(L1_SYNC_PACKET);
	burst_level();
	if (l1_pdch_block_start(next))
		l1_call_gain_move();
	for (unsigned int i = 0; i < TX_SLOTS; i++) {
		if (!l1.pdch_tx[i].slot.active || (uint32_t)(next - l1.pdch_tx[i].fn) >= BLOCK)
			continue;
		tx = &l1.pdch_tx[i].slot;
		tx_first = next == l1.pdch_tx[i].fn;
	}
	l1_win_frame(w);
	if (on)
		l1.pdch_carrier = l1_assigned_carrier(&l1.packet, l1.cell, next);
	if (on && l1_neighbour_window(bank)) {
		l1_dsp_mon_index(UINT16_MAX);
		return;
	}
	struct l1_ptcch_frame ptcch = {0};
	if (l1.pdch_phase == PHASE_ON)
		ptcch = l1_ptcch_frame(&l1.ptcch, next, l1.pdch_tn);
	if (ptcch.tx || ptcch.rx) {
		ptcch_window(bank, w, ptcch);
	} else if (on && interference_frame(next, l1.pdch_carrier)) {
		interference_window(bank, w, l1.pdch_carrier);
	} else if (on) {
		uint16_t gain = l1_call_gain(l1.pdch_carrier);

		l1_slots_receive(bank, l1.pdch_carrier, gain);
		l1_level_window(l1.pdch_carrier, gain);
		l1_win_rx(w);
		if (tx_first)
			l1.pdch_tx_pcl = l1_tx_pdch_pcl(l1.pdch_carrier.band, l1.pdch_tn);
		/* Without a timing advance no normal burst goes out: the block is lost on the air. An
		 * access burst has none, for the network to measure it (EL71 A0BAF780). */
		bool access = tx && is_access(tx->len);

		if (tx && (access || l1.pdch_ta_valid) && l1_tx_window(l1.pdch_carrier, l1.pdch_tx_pcl)) {
			l1_slots_transmit(bank, l1.pdch_carrier);
			l1_win_tx(w, l1_high_band(l1.pdch_carrier.band), access ? 0 : l1.pdch_ta, !access);
		}
		if (!l1_neighbour_quiet(next)) {
			l1_packet_slots(bank);
			l1_win_monitor(w);
		}
	}
	l1_win_close(w);
	/* The index stays while the interference's results come in. */
	if (!interf_window.on)
		l1_dsp_mon_index(UINT16_MAX);
	else if (interf_window.frame == l1.frames)
		l1_dsp_mon_index(1);
	l1_publish(bank, w);
}

/* A packet access's CHANNEL REQUEST still waiting for its
 * slot when a packet channel is established: the channel ended the access, answered or aborted by
 * a downlink assignment (3.5.2.1.2), and the burst is dropped. Sent after the channel, as it
 * waited for, it asked the network for an uplink TBF nobody would use. */
static void drop_packet_access(void) {
	if (l1_packet_ra(l1.rach_ra))
		l1_cancel_rach();
}

/* An assignment's values wait for its start. A newer order for the channel as it is replaces them,
 * but for the index: that of the other direction's TBF may end meanwhile. */
static void param(const struct gsm_l1_pdch_param *p) {
	if (!p->starts || !l1_pdch_wait_slot(l1.fn, p->start_fn)) {
		if (p->timing_advance != GSM_L1_PDCH_TA_KEEP)
			later.timing_advance = GSM_L1_PDCH_TA_KEEP;
		if (p->tx_power != GSM_L1_PDCH_POWER_KEEP)
			later.starts = false; /* an access */
		if (p->has_power && p->power.cell_alpha == GSM_L1_PDCH_POWER_KEEP)
			later.has_power = false;
		set_param(p);
		return;
	}
	if (!later.starts)
		later = (struct gsm_l1_pdch_param){.timing_advance = GSM_L1_PDCH_TA_KEEP};
	later.tx_power = GSM_L1_PDCH_POWER_KEEP;
	later.starts = true;
	later.start_fn = p->start_fn;
	if (p->timing_advance != GSM_L1_PDCH_TA_KEEP)
		later.timing_advance = p->timing_advance;
	if (p->has_ptcch) {
		later.has_ptcch = true;
		later.ptcch.index = p->ptcch.index;
		later.ptcch.tn = p->ptcch.tn;
		later.ptcch.wide = p->ptcch.wide;
	}
	if (p->has_power) {
		later.has_power = true;
		later.power = p->power;
	}
}

static void hold(const struct gsm_l1_msg *m, uint8_t usf) {
	again.on = true;
	again.start_fn = m->pdch_req.start_fn;
	again.assignment = m->pdch_req.assignment;
	again.tn = m->pdch_req.tn & 7u;
	again.tsc = m->pdch_req.tsc;
	again.ul = m->pdch_req.uplink;
	again.usf = usf;
	again.ul_ref = m->pdch_req.ul_ref;
}

/* l1_sched.c: PDCH_REQ, PDCH_UL_REQ and PDCH_PARAM_REQ. */
void l1_pdch_apply(const struct gsm_l1_msg *m) {
	switch (m->type) {
	case GSM_L1_PDCH_PARAM_REQ:
		param(&m->pdch_param);
		break;
	case GSM_L1_PDCH_REQ: {
		uint8_t usf = m->pdch_req.usf_assigned ? m->pdch_req.usf : L1_PDCH_NO_USF;
		uint32_t start_fn = m->pdch_req.start_fn;

		if (m->pdch_req.tn == GSM_L1_PDCH_NONE) {
			again.on = false;
			later.starts = false;
			if (l1.pdch_phase == PHASE_ON) {
				retire_data(l1.fn + GSM_L1_HYPERFRAME / 2u);
				l1.pdch_release_frames = 0;
				l1.pdch_phase = PHASE_RELEASE;
				l1.pdch_ul = false;
			} else if (l1.pdch_phase != PHASE_BACK && l1.pdch_phase != PHASE_RELEASE) {
				l1_pdch_reset();
			}
			break;
		}
		drop_packet_access();
		if (!m->pdch_req.changes) {
			if (start_fn >= GSM_L1_HYPERFRAME)
				later.starts = false;
		} else if (!l1_pdch_wait_slot(l1.fn, m->pdch_req.change_fn)) {
			break; /* the change is made already */
		}
		/* Return the TPU frame from the old slot before adopting the new one.
		 * Otherwise both the receive window and the eventual correction use
		 * a slot number that does not match the hardware frame. */
		if (l1.pdch_phase == PHASE_BACK || (moved && (m->pdch_req.tn & 7u) != l1.pdch_tn)) {
			bool wait = l1.pdch_phase == PHASE_ON && l1.pdch_ul &&
			            l1_pdch_wait_slot(l1.fn + RTS_LEAD, start_fn);
			if (!wait && l1.pdch_phase != PHASE_BACK && l1.pdch_phase != PHASE_RELEASE) {
				l1.pdch_phase = PHASE_RELEASE;
				l1.pdch_release_frames = 0;
				l1.pdch_ul = false;
			}
			hold(m, usf);
			break;
		}
		if (l1.pdch_phase != PHASE_OFF && l1.pdch_phase != PHASE_RELEASE &&
		    (l1_pdch_wait_slot(l1.fn, start_fn) || (again.on && again.start_fn == start_fn))) {
			hold(m, usf);
			break;
		}
		if (!m->pdch_req.changes)
			again.on = false;
		if (l1.pdch_phase == PHASE_OFF) {
			l1.pdch_phase = PHASE_STOP;
			l1_call_gain_start(l1_assigned_carrier(&m->pdch_req.assignment, l1.cell, l1.fn + 1u));
		} else if (l1.pdch_phase == PHASE_RELEASE) {
			l1.pdch_phase = PHASE_ON; /* the channel again before it ended: it goes on */
		}
		l1.packet = m->pdch_req.assignment;
		l1.pdch_tn = m->pdch_req.tn & 7u;
		l1.pdch_tsc = m->pdch_req.tsc;
		l1.pdch_ul = m->pdch_req.uplink != 0;
		if (usf != l1.pdch_new_usf || m->pdch_req.ul_ref != l1.pdch_ul_ref)
			retire_data(l1.fn + GSM_L1_HYPERFRAME / 2u);
		l1.pdch_new_usf = usf;
		l1.pdch_ul_ref = m->pdch_req.ul_ref;
		interference_start();
		break;
	}
	case GSM_L1_PDCH_UL_REQ: {
		unsigned int idx = TX_SLOTS;
		uint32_t local_fn = l1_pdch_local_fn(l1.fn, m->pdch_ul.fn);
		bool access = is_access(m->pdch_ul.len);
		bool control = access || (m->pdch_ul.block[0] & 0xC0u) == 0x40u;

		l1.pdch_stat.ul_req++;
		if (l1.pdch_phase != PHASE_ON || m->pdch_ul.tn != l1.pdch_tn ||
		    (!access && gsm_l1_pdch_coding(m->pdch_ul.len) < 0) ||
		    (!access && control && m->pdch_ul.len != GSM_L1_BLOCK_BYTES) ||
		    !l1_pdch_block_start(m->pdch_ul.fn)) {
			l1.pdch_stat.tx_late++;
			break;
		}
		if (!access && m->pdch_ul.block[0] == 0x7Fu) {
			l1.pdch_stat.tx_dummy++; /* the upper layers' filler on a grant: the network skips it */
			break;
		}
		bool changed = again.on && !l1_pdch_wait_slot(local_fn, again.start_fn);
		if ((changed ? again.usf : l1.pdch_new_usf) == L1_PDCH_NO_USF && !control) {
			/* A late reply to an RTS cannot reinstate a withdrawn allocation. */
			l1.pdch_stat.tx_late++;
			break;
		}
		for (unsigned int i = 0; i < TX_SLOTS; i++) {
			if (!l1.pdch_tx[i].slot.pending && !l1.pdch_tx[i].slot.active)
				idx = i;
		}
		if (idx == TX_SLOTS && control) {
			/* No slot: a control block takes the place of a data block waiting (the network
			 * polls for the control block, and the data block comes again on its nack). */
			for (unsigned int i = 0; i < TX_SLOTS; i++) {
				if (l1.pdch_tx[i].slot.pending && !is_control(&l1.pdch_tx[i].slot))
					idx = i;
			}
			if (idx != TX_SLOTS)
				l1.pdch_stat.tx_preempted++;
		}
		if (idx == TX_SLOTS) {
			l1.pdch_stat.tx_full++;
			break;
		}
		if ((int32_t)(local_fn - (l1.fn + UL_LEAD)) <= 0)
			l1.pdch_stat.tx_late++; /* past its block's record: data goes at a later block, control not at all */
		l1.pdch_tx[idx].slot.len = m->pdch_ul.len;
		memcpy(l1.pdch_tx[idx].slot.block, m->pdch_ul.block, m->pdch_ul.len);
		l1.pdch_tx[idx].fn = local_fn;
		l1.pdch_tx[idx].req_fn = m->pdch_ul.fn;
		l1.pdch_tx[idx].slot.pending = true;
		break;
	}

	default:
		break;
	}
}
