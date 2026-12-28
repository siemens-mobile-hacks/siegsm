/* SPDX-License-Identifier: MIT */
/*
 * The traffic channel: a full- or half-rate channel on one timeslot of the serving cell
 * (doc/hw/gsm-l1.md fact 23, gsm-l1-dsp.md facts 34-37). As the stock runs it, the DSP carries the
 * channel from one TCH_26 command and the TPU frame is moved onto the timeslot (the frame that
 * starts the channel is made longer by it), so that the windows keep the positions they have on
 * timeslot 0: the receive and transmit on scheduled bursts, with one monitor per frame. Layer 1
 * moves the blocks of the fast and slow associated control channels between the upper layers and
 * the DSP's buffers. The speech frames are the DSP's own: the host opens their audio path.
 */
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_internal.h"
#include "l1_level.h"
#include "l1_timing.h"

#define MF         26u
#define SACCH_MF   104u /* the SACCH multiframe: four traffic multiframes */
#define BLOCK      4u
#define TS_TICKS   1250u
#define FACCH_FRAMES 8u /* a FACCH/F block takes half of each of eight frames */
/* TS 45.008 8.4.1, gsm-l1-dsp.md fact 57. Relative to the reporting
 * period the bursts are at 12, 38, 64 and 90, on both links. */
unsigned int l1_sacch_age(uint32_t fn, unsigned int tn) {
	unsigned int fourth = (90u + 13u * tn) % SACCH_MF;

	return (fn % SACCH_MF + SACCH_MF - fourth) % SACCH_MF;
}

/* The channel's DSP work uses XRAM that the host's DSP decoders use too (doc/hw/dsp-memory-map.md
 * fact 26): claimed while dm_tch, from before its TCH_26. Not in l1, which the start clears. */
static bool xram_claimed;

static unsigned int traffic_phase(void) {
	return gsm_l1_tch_phase(l1.dm_chan_nr, l1.dm_tn);
}

/* The radio windows are relative to the frame interrupt on both SDCCH and TCH
 * (gsm-l1.md facts 23–24a). Never shorten a frame with a burst in progress. */
static void move_slot(uint8_t tn) {
	if (tn == l1.frame_tn)
		return;
	unsigned int slots = (tn + 8u - l1.frame_tn) % 8u;

	l1_frame_shift(L1HW_TPU_FRAME_TICKS + TS_TICKS * slots);
	if (tn < l1.frame_tn)
		l1.fn++;
	l1.frame_tn = tn;
}

/* One aligned word publishes both fields from the frame IRQ to layer23. */
static volatile int quality = -1;
static struct {
	unsigned int errors, subset, blocks;
	bool sacch, sid;
	unsigned int previous, sacch_errors;
	bool subset_stolen;
} period;

/* The levels of the period's bursts, -dBm x 8. */
static volatile int rxlev = -1;
static struct {
	uint32_t full, sub;
	uint8_t full_n, sub_n;
} levels;

static void reset_quality(void) {
	quality = -1;
	rxlev = -1;
	memset(&period, 0, sizeof(period));
	memset(&levels, 0, sizeof(levels));
}

int gsm_l1_tch_rxlev(void) {
	return rxlev;
}

int gsm_l1_tch_quality(void) {
	return quality;
}

static unsigned int rxqual(unsigned int errors, unsigned int bits) {
	unsigned int q = 0;
	while (q < 7 && errors * 500u >= bits) {
		q++;
		bits *= 2;
	}
	return q;
}

/* TS 45.008 sections 8.3-8.4 and gsm-l1-dsp.md fact 58. A negative
 * control count denotes no result. The full-rate SID block is at FN 59. Half-rate
 * SUB uses the two speech blocks for the assigned subchannel. */
/* TCH/H carries twelve traffic bursts and one SACCH burst in 26 frames.
 * The traffic parity changes after the first SACCH position. */
bool l1_tch_burst(uint32_t fn, uint8_t nr) {
	if (!gsm_l1_half_rate(nr))
		return true;
	unsigned int f = fn % MF;
	return ((f & 1u) ^ (f > 12u && f < 25u)) == ((nr >> 3) & 1u);
}

/* FACCH/H replaces a pair of speech results. The stock retains the
 * preceding count (A0BB1832) and removes it at A0BB189A. */
static void half_measure(uint32_t fn, int facch, uint16_t speech) {
	unsigned int f = fn % MF;
	bool second = f == 7 || f == 16 || f == 24;
	if (second && facch >= 0) {
		period.errors -= period.previous;
		period.errors += facch;
		period.blocks++;
		return;
	}
	if (!second)
		period.previous = 0;
	if (speech > 211)
		return;
	period.errors += speech;
	period.blocks++;
	/* Subchannel 0 ends at 6/58, subchannel 1 at 20/72. The paired
	 * DSP result for the first subchannel arrives at 7/59. */
	bool sid = fn % 52u == ((traffic_phase() & 1u) ? 20u : 7u);
	if (sid)
		period.subset += speech;
	if (!second)
		period.previous = speech;
}

void l1_tch_measure(uint32_t fn, int facch, uint16_t speech, int sacch) {
	bool half = gsm_l1_half_rate(l1.dm_chan_nr);
	unsigned int frame = fn % MF;
	if (fn % SACCH_MF == 13u * traffic_phase()) {
		if (period.blocks == 24 && period.sacch && (half || period.sid)) {
			unsigned int full = rxqual(period.errors, 24 * (half ? 211 : 378) + 456);
			unsigned int sub = period.subset_stolen ? rxqual(period.sacch_errors, 456) :
			                   rxqual(period.subset, (half ? 2 * 211 : 378) + 456);
			quality = (int)(full | (sub << 4));
			l1.tch_stat.periods++;
			l1.tch_stat.last_quality = (uint8_t)quality;
		} else {
			quality = -1;
		}
		memset(&period, 0, sizeof(period));
	}
	if (sacch >= 0 && !period.sacch) {
		period.errors += sacch;
		period.subset += sacch;
		period.sacch = true;
		period.sacch_errors = sacch;
	}
	if (half) {
		/* A0BB1954 samples presence separately from the FACCH result.
		 * A0BB1C10 drops both SID counts if either window was stolen. */
		unsigned pos = fn % 52u;
		bool check = (traffic_phase() & 1u) ? pos == 17 || pos == 25 : pos == 7;
		if (check && l1hw_dsp_shared_get(L1_W_TCH_FACCH_PRESENT))
			period.subset_stolen = true;
	}
	if (frame != 3 && frame != 7 && frame != 11 && frame != 16 && frame != 20 && frame != 24)
		return;
	if (half) {
		half_measure(fn, facch, speech);
		return;
	}
	if (facch < 0 && speech > 378)
		return;
	unsigned int e = facch < 0 ? speech : facch - (facch >> 3) - (facch >> 4);
	period.errors += e;
	period.blocks++;
	if (fn % SACCH_MF == 59) {
		period.subset += e;
		period.sid = true;
	}
}

static void tch_xram(bool claim) {
	if (claim == xram_claimed)
		return;
	xram_claimed = claim;
	if (claim)
		l1hw_dsp_xram_claim();
	else
		l1hw_dsp_xram_release();
}

void l1_tch_xram_release(void) {
	reset_quality();
	tch_xram(false);
}

/* TS 45.008 8.3: the subset is the SACCH's bursts and those of the SID frame. */
static bool subset_burst(uint32_t fn) {
	if (l1_sacch_age(fn, traffic_phase()) % MF == 0)
		return true;
	if (!gsm_l1_half_rate(l1.dm_chan_nr))
		return fn % SACCH_MF >= 52u && fn % SACCH_MF < 60u;
	unsigned int f = fn % 52u;

	return traffic_phase() & 1u ? f >= 14u && f < 21u : f < 7u;
}

/* EL71 A0BAE12E: with DTX a burst off the BCCH carrier may not have been sent, so that one of the
 * full set counts, for the level and the gain, only when it was received well (0x17C). */
#define SENT_QUALITY 0x17Cu

/* Word 0x18A: the DSP's encoder has nothing to say in the next burst; 0x18B: some were left out
 * (gsm-l1-dsp.md fact 68). */

/* DTX_ON when what the cell allows this channel changes. */
static void dtx_order(void) {
	bool on = gsm_l1_half_rate(l1.dm_chan_nr) ? l1.dtx_half : l1.dtx_full;
	uint16_t param = on;

	if (on != l1.dtx_on && !l1_dsp_pending() && l1_dsp_send(L1_CMD_DTX_ON, &param, 1) == 0)
		l1.dtx_on = on;
}

/* A full-rate channel's idle frame. */
static bool idle_frame(uint32_t fn) {
	return !gsm_l1_half_rate(l1.dm_chan_nr) && l1_sacch_age(fn, traffic_phase()) % MF == 13u;
}

/* EL71 A0BB0B5C: a silent burst stays out; the SACCH's, the SID frame's and the idle frame's never. */
static bool dtx_skip(uint32_t fn) {
	return l1.dtx_on && !idle_frame(fn) && !subset_burst(fn) && l1hw_dsp_shared_get(L1_W_DTX_SKIP) != 0;
}

bool l1_tch_dtx_used(void) {
	return l1.dm_tch && l1.dtx_on && l1hw_dsp_shared_get(L1_W_DTX_USED) != 0;
}

static void measure_burst(uint32_t fn) {
	struct l1_burst b;

	if (fn % SACCH_MF == 13u * traffic_phase()) {
		if (levels.sub_n) {
			unsigned int sub = l1_agc_rxlev((int32_t)(levels.sub / levels.sub_n));
			unsigned int full = levels.full_n ? l1_agc_rxlev((int32_t)(levels.full / levels.full_n)) : sub;

			rxlev = (int)(full | sub << 8);
		} else {
			rxlev = -1;
		}
		memset(&levels, 0, sizeof(levels));
	}
	if (idle_frame(fn) || !l1_tch_burst(fn, l1.dm_chan_nr))
		return;
	bool sub = subset_burst(fn);
	bool sent = sub || (l1.tch_rx.arfcn == l1.cell.arfcn && l1.tch_rx.band == l1.cell.band) ||
	            l1_timing_quality(l1hw_dsp_shared_get(L1_W_BURST_QUALITY)) >= SENT_QUALITY;

	l1_sync_burst(sub ? L1_SYNC_CHANNEL : L1_SYNC_TRAFFIC);
	if (!l1_call_burst(&b, sent) || !l1_level_counts(b.c))
		return;
	l1.rxlev = l1_agc_rxlev(b.power);
	levels.full += b.power;
	levels.full_n++;
	if (sub) {
		levels.sub += b.power;
		levels.sub_n++;
	}
}

static void dl_ind(uint8_t link_id, uint32_t fn, uint16_t errors,
                   const uint8_t block[GSM_L1_BLOCK_BYTES]) {
	struct gsm_l1_msg ind;

	memset(&ind, 0, sizeof(ind));
	ind.type = GSM_L1_DATA_IND;
	ind.data_ind.cell = link_id == GSM_L1_LINK_SACCH ? l1.sacch_rx : l1.tch_rx;
	ind.data_ind.chan_nr = l1.dm_chan_nr;
	ind.data_ind.link_id = link_id;
	ind.data_ind.fn = fn;
	ind.data_ind.num_biterr = errors > UINT8_MAX ? UINT8_MAX : (uint8_t)errors;
	l1_read_burst_level();
	ind.data_ind.rx_level = l1.rxlev;
	ind.data_ind.fire_crc = block ? GSM_L1_CRC_OK : GSM_L1_CRC_BAD;
	if (block)
		memcpy(ind.data_ind.block, block, GSM_L1_BLOCK_BYTES);
	(void)l1_ring_put(&l1.ind, &ind);
}

void l1_tch_downlink(void) {
	uint32_t next = l1.fn + 1u;
	uint8_t block[GSM_L1_BLOCK_BYTES];

	uint16_t errors;
	unsigned int f = l1.fn % MF;
	/* The schedule consumes a control result once per speech block
	 * on full rate and once per pair on half rate. */
	bool check = f == 7 || f == 16 || f == 24 ||
	             (!gsm_l1_half_rate(l1.dm_chan_nr) && (f == 3 || f == 11 || f == 20));
	int result = check ? l1_dsp_tch_dl(block, true, &errors) : 0;
	int facch = result ? errors : -1;
	int sacch = -1;
	/* The frame before was short: its block may have come too late for its own step. */
	if (l1_neighbour_idle() && !result)
		result = l1_dsp_tch_dl(block, true, &errors);
	if (result < 0) {
		if (!l1.tch_stat.bad) {
			l1.tch_stat.first_bad = l1.fn;
			l1.tch_stat.first_errors = errors;
		}
		l1.tch_stat.last_bad = l1.fn;
		l1.tch_stat.bad++;
	} else if (result > 0) {
		dl_ind(0, l1.fn, errors, block);
		l1.tch_stat.facch_rx++;
		l1.block_read = true; /* the DSP is between blocks here (gsm-l1-dsp.md fact 30) */
	}
	/* EL71 A0BAE4AC consumes one result just after the fourth burst.
	 * A partial period at activation is acknowledged without reading. */
	if (l1_sacch_age(next, traffic_phase()) == 1u) {
		if (!l1.tch_sacch_started) {
			l1hw_dsp_shared_set(L1_W_TCH_DL_SACCH, 3);
		} else {
			result = l1_dsp_tch_dl(block, false, &errors);
			if (result < 0)
				l1.tch_stat.sacch_crc++;
			if (!result) {
				l1.tch_stat.sacch_missing++;
				/* A missing scheduled block also counts for supervision. */
				errors = l1hw_dsp_shared_get(L1_W_TCH_DL_SACCH - 1u);
				l1hw_dsp_shared_set(L1_W_TCH_DL_SACCH, 3);
			}
			dl_ind(GSM_L1_LINK_SACCH, l1.fn, errors, result > 0 ? block : NULL);
			if (result > 0) {
				l1_tx_param(block[0], block[1]);
				l1_sacch_options(block);
				l1.tch_stat.sacch_rx++;
			}
			sacch = errors;
		}
	}
	l1_tch_measure(l1.fn, facch, l1hw_dsp_shared_get(L1_W_SPEECH_ERRORS), sacch);
	/* The partial period at activation has no measurement. After the first
	 * complete SACCH the new quality is ready eleven frames before the write. */
	if (l1.tch_sacch_started && l1.fn % SACCH_MF == 13u * traffic_phase()) {
		struct gsm_l1_msg ind = {.type = GSM_L1_TCH_PERIOD_IND, .tch_period_chan = l1.dm_chan_nr};
		(void)l1_ring_put(&l1.ind, &ind);
	}
}

/* TS 45.003, FACCH/H mapping. The six traffic bursts can straddle
 * the SACCH and idle positions, neither of which carries FACCH. */
static uint32_t facch_end(uint32_t next) {
	if (!gsm_l1_half_rate(l1.dm_chan_nr))
		return next + FACCH_FRAMES;
	for (unsigned bursts = 0; bursts < 6; next++) {
		unsigned int f = next % MF;
		if (f != 12 && f != 25 && l1_tch_burst(next, l1.dm_chan_nr))
			bursts++;
	}
	return next;
}

/* EL71 A0BAE0C2. Both HR schedules use the same three positions.
 * The full-rate set repeats every 13 frames, independent of TN. */
static bool facch_due(uint32_t fn) {
	unsigned int pos = fn % MF;
	if (gsm_l1_half_rate(l1.dm_chan_nr))
		return pos == 5 || pos == 14 || pos == 23;
	pos %= 13u;
	return pos == 1 || pos == 5 || pos == 10;
}

/* EL71 A0BAE10A primes the DSP at channel setup. At each unused
 * A0BAE0C2 opportunity the LAPDm fill replaces the preceding payload
 * without a transmit request. */
static void fill_facch(void) {
	uint8_t fill[GSM_L1_BLOCK_BYTES];
	l1_fill_frame(fill);
	l1_dsp_tch_ul(fill, L1_W_TCH_UL_FACCH);
}

void uplink_tch(void) {
	uint32_t next = l1.fn + 1u;

	if (facch_due(l1.fn)) {
		if (l1.tx_dcch.pending && !l1.tx_dcch.active && !l1.ho.access) {
			l1_dsp_tch_ul(l1.tx_dcch.block, L1_W_TCH_UL_FACCH);
			l1_dsp_tch_facch_go();
			l1_block_started(&l1.tx_dcch, facch_end(next));
			l1.tch_stat.facch_tx++;
		} else {
			fill_facch();
		}
	}
	/* The SACCH block goes to its buffer in the frame before its first burst; one asked for later
	 * waits for the next period. */
	if (l1_sacch_age(next, traffic_phase()) != MF - 1u)
		return;
	/* A0BAE506 starts a complete reception period. SieGSM can have
	 * no new report queued at this preparation opportunity. */
	l1.tch_sacch_started = true;
	l1_fill_uplink(&l1.tx_acch);
	if (l1.tx_acch.pending && !l1.tx_acch.active && !l1.ho.access) {
		l1_tx_sacch_header(l1.tx_acch.block);
		l1_dsp_tch_ul(l1.tx_acch.block, L1_W_TCH_UL_SACCH);
		l1_block_started(&l1.tx_acch, next + BLOCK);
		l1.tch_stat.sacch_tx++;
	}
}

/*
 * The frame start: the channel's command once the DSP is free, which moves the frame onto the
 * timeslot in the same interrupt (as the stock's correction follows its TCH_26 by 13 us); and the
 * end of a release, which moves it back.
 */
void l1_tch_frame_start(void) {
	uint8_t sub = gsm_l1_half_rate(l1.dm_chan_nr) ? (l1.dm_chan_nr >> 3) & 1u : 0;
	tch_xram(l1.dm_tch);
	if (!l1.dm_tch) {
		move_slot(l1.dm ? l1.dm_tn : 0);
		return;
	}
	if (l1.tch_restart) {
		if (!l1.dsp_ready || l1_dsp_pending() ||
		    l1_dsp_tch26(l1.dm_tn, l1.dm_tsc, l1.fn + 1u, l1.tch_type, sub) != 0)
			return;
		reset_quality();
		l1.tch_restart = l1.dtx_on = false; /* TCH_26 starts without DTX */
	} else if (l1.tch_phase == 1u) {
		if (!l1.dsp_ready || l1_dsp_pending())
			return;
		fill_facch();
		uint32_t first = l1.fn + 1u + (l1.dm_tn < l1.frame_tn);
		if (l1_dsp_tch26(l1.dm_tn, l1.dm_tsc, first, l1.tch_type, sub) != 0)
			return;
		reset_quality();
		l1.dtx_on = false;
		l1.tch_phase = 2;
		l1.tch_stat.fn = first;
		l1.tx_dcch.active = l1.tx_acch.active = false;
		move_slot(l1.dm_tn);
	} else if (l1.tch_phase == 3u) {
		/* The frame runs on to timeslot 0 of the frame after the next, which the next interrupt
		 * starts: that frame is the one skipped. */
		l1_frame_shift(L1HW_TPU_FRAME_TICKS + TS_TICKS * (8u - l1.frame_tn));
		l1.frame_tn = 0;
		l1.fn++;
		l1.tch_phase = l1.tch_again ? 1u : 0u;
		l1.tch_again = false;
		l1.dm_tch = l1.tch_phase != 0u;
	}
}

/* EL71 A0C80DE2: every traffic frame, not the SACCH's nor the idle one. */
static void access_burst(struct l1_win *w, uint32_t fn) {
	unsigned int age = l1_sacch_age(fn, traffic_phase()) % MF;

	if (age != 0 && age != 13u && l1_handover_access() && l1_tx_window(l1.dm_carrier, l1.tx_level))
		l1_win_tx(w, l1_high_band(l1.dm_carrier.band), 0, false);
}

/*
 * The mid-frame step, once the frame's bursts are decoded: the downlink blocks, the uplink ones
 * and the next frame's window: the receive, the transmit and the monitor of every traffic frame.
 * While the channel starts or ends (the DSP not yet on it, or off it) the window is empty.
 */
bool l1_tch_frame_step(unsigned int bank) {
	uint32_t next = l1.fn + 1u;
	struct l1_mon_hist *hist = &l1.hist[l1.frames % 3u];
	bool on = l1.tch_phase == 2u, empty = L1_IDLE_FRAME_EMPTY && idle_frame(next);
	struct l1_win *w = l1_win_begin();

	if (on) {
		measure_burst(l1.fn);
		l1_tch_downlink();
		dtx_order();
	}
	(void)l1_cipher_poll();
	l1_read_monitors(hist);
	memset(hist, 0, sizeof(*hist));
	if (on && l1_neighbour_window(bank)) {
		l1_dsp_mon_index(UINT16_MAX);
		return true;
	}
	l1_win_frame(w);
	if (on && !empty && l1_tch_burst(next, l1.dm_chan_nr)) {
		/* Retain the carrier of the frame reported to layer 23 across a retune. */
		l1.tch_rx = l1.dm_carrier;
		if (l1_sacch_age(next, traffic_phase()) == 0)
			l1.sacch_rx = l1.dm_carrier;
		uint16_t gain = l1_call_gain(l1.dm_carrier);

		l1_slots_receive(bank, l1.dm_carrier, gain);
		l1_level_window(l1.dm_carrier, gain);
		l1_win_rx(w);
		l1_slots_transmit(bank, l1.dm_carrier);
		if (l1.ho.access)
			access_burst(w, next);
		else if (dtx_skip(next))
			l1.tch_stat.dtx++;
		else if (l1_tx_window(l1.dm_carrier, l1.tx_level))
			l1_win_tx(w, l1_high_band(l1.dm_carrier.band), l1.dm_ta, true);
	}
	if (on) {
		if (!l1_neighbour_quiet(next) && !empty) {
			l1_dedicated_slots(bank, false);
			l1_win_monitor(w);
		}
		l1.tch_stat.ta = l1.dm_ta;
	}
	l1_win_close(w);
	l1_dsp_mon_index(UINT16_MAX); /* the level is read from the bursts (l1_camp.c) */
	l1_publish(bank, w);
	return true;
}

/* The release (DM_REL_REQ, taken at a frame start): IDLE as the stock ends the channel
 * (T-EL71-TCH 87.9793 s); the frame goes back on timeslot 0 at the next frame start (87.9840 s),
 * l1_tch_frame_start(). */
void l1_tch_release(void) {
	reset_quality();
	l1.tch_again = l1.tch_restart = false;
	if (l1.tch_phase == 1u) {
		l1.dm_tch = false;
		l1.tch_phase = 0;
	} else if (l1.tch_phase == 2u) {
		(void)l1_dsp_send(L1_CMD_IDLE, NULL, 0);
		l1.tch_phase = 3;
	}
}

/* The channel left at once, with the scheduler leaving the camp: IDLE, and the frame back on
 * timeslot 0 in the frame that starts now, whose successor is the frame after the next. */
void l1_tch_off(void) {
	bool traffic = l1.dm_tch && l1.tch_phase >= 2u;

	l1_tch_cut();
	if (traffic && !l1.frame_tn) {
		l1_frame_shift(2u * L1HW_TPU_FRAME_TICKS);
		l1.fn++;
	} else {
		move_slot(0);
	}
}

void l1_tch_cut(void) {
	reset_quality();
	l1.tch_again = l1.tch_restart = false;
	tch_xram(false);
	if (!l1.dm_tch)
		return;
	if (l1.tch_phase == 2u)
		(void)l1_dsp_send(L1_CMD_IDLE, NULL, 0);
	l1.dm_tch = false;
	l1.tch_phase = 0;
}
