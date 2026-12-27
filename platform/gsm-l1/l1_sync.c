/* SPDX-License-Identifier: MIT */
/*
 * The frame steps of the power scan and of the FCCH/SCH search (doc/hw/gsm-l1.md facts 15-16,
 * gsm-l1-dsp.md facts 11-13): the gsm-sync test's sequence, run from the frame interrupt.
 */
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_internal.h"

#define TICKS_PER_BIT 8u
#define FC_HYST       0x23u

/* ---- the power scan: four channels a frame (gsm-l1.md fact 32) ---- */

#define SCAN_PASSES  5u  /* the first scan of a channel since the radio's start */
#define SCAN_ROUNDS  11u /* a later one: at most, until each has SCAN_ENOUGH readings */
#define SCAN_ENOUGH  2u
#define SCAN_LATENCY 4u  /* frames until a window's reading has moved its channel's gain */
#define SCAN_EARLY   0x4000u /* in scan_req: a reading of the first L1_SCAN_SETTLE passes */
#define SCAN_MESSAGES 3u /* a frame, once all is measured */

static struct {
	uint16_t sum[L1HW_RF_CHANNELS];
	uint8_t count[L1HW_RF_CHANNELS];
	uint8_t known[(L1HW_RF_CHANNELS + 7u) / 8u];
} scan;

static bool scan_wanted(unsigned int at) {
	return !l1.scan_bands || (l1.scan_bands & (1u << l1hw_rf_channel(at).band));
}

void l1_sched_scan_reset(void) {
	memset(scan.known, 0, sizeof(scan.known));
}

void l1_sched_scan_start(void) {
	l1.scan_at = l1.scan_from;
	l1.scan_tail = l1.scan_pass = 0;
	l1.scan_pass_frame = l1.frames;
	l1.scan_first = l1.scan_measured = false;
	for (unsigned int i = l1.scan_from; i < l1.scan_to; i++) {
		scan.sum[i] = 0;
		scan.count[i] = 0;
		if (scan_wanted(i) && !(scan.known[i / 8u] & (1u << (i % 8u))))
			l1.scan_first = true;
	}
	memset(l1.hist, 0, sizeof(l1.hist));
	for (unsigned int h = 0; h < 3; h++)
		memset(l1.hist[h].scan_req, 0xFF, sizeof(l1.hist[h].scan_req));
}

/* The next channel to measure; with none, *done tells the end of the scan from a pass that waits
 * for the readings of the one before. */
static bool scan_next(unsigned int *at, bool *done) {
	*done = false;
	for (;;) {
		while (l1.scan_at < l1.scan_to) {
			unsigned int i = l1.scan_at++;

			if (!scan_wanted(i) || (!l1.scan_first && scan.count[i] >= SCAN_ENOUGH))
				continue;
			l1.scan_measured = true;
			*at = i;
			return true;
		}
		if (l1.frames - l1.scan_pass_frame < SCAN_LATENCY)
			return false;
		if (!l1.scan_measured || l1.scan_pass + 1u >= (l1.scan_first ? SCAN_PASSES : SCAN_ROUNDS)) {
			*done = true;
			return false;
		}
		l1.scan_pass++;
		l1.scan_pass_frame = l1.frames;
		l1.scan_measured = false;
		l1.scan_at = l1.scan_from;
	}
}

static void scan_measure(uint16_t req, uint16_t used, int16_t level) {
	unsigned int at = req & (SCAN_EARLY - 1u);
	struct l1hw_rf_channel ch = l1hw_rf_channel(at);
	uint16_t value = l1_agc_scanned((struct gsm_l1_channel){.band = ch.band, .arfcn = ch.arfcn}, used,
	                                level, (req & SCAN_EARLY) != 0);

	if (value == L1_SCAN_NONE)
		return;
	scan.sum[at] = (uint16_t)(scan.sum[at] + value);
	scan.count[at]++;
}

void l1_flush_scan(void) {
	if (l1.scan_ind.pm_ind.n == 0)
		return;
	l1.scan_ind.flags |= GSM_L1_F_LAST;
	if (l1_ring_put(&l1.ind, &l1.scan_ind))
		l1.scan_ind.pm_ind.n = 0;
}

/* Every channel of the range with its mean, from scan_from on; false once the last ones are
 * out. A full ring gets them a frame later. */
static bool scan_report(void) {
	struct gsm_l1_msg *ind = &l1.scan_ind;

	for (unsigned int k = 0; k < SCAN_MESSAGES; k++) {
		if (ind->pm_ind.n == GSM_L1_PM_MAX) {
			if (!l1_ring_put(&l1.ind, ind))
				return true;
			ind->pm_ind.n = 0;
		}
		for (; l1.scan_from < l1.scan_to; l1.scan_from++) {
			unsigned int i = l1.scan_from;
			struct l1hw_rf_channel ch = l1hw_rf_channel(i);

			if (!scan_wanted(i))
				continue;
			if (ind->pm_ind.n == GSM_L1_PM_MAX)
				break;
			ind->pm_ind.m[ind->pm_ind.n++] = (struct gsm_l1_meas){
			        .c = {.band = ch.band, .arfcn = ch.arfcn},
			        .rxlev = scan.count[i] ? l1_agc_scan_rxlev(scan.sum[i] / scan.count[i]) : 0};
			scan.known[i / 8u] |= (uint8_t)(1u << (i % 8u));
		}
		if (l1.scan_from >= l1.scan_to) {
			l1_flush_scan();
			return ind->pm_ind.n != 0;
		}
	}
	return true;
}

/*
 * Four channels a frame, into the result region of the frame's parity. The window published
 * here runs next frame and is read three interrupts on (hist[frames % 3]), so two more windows
 * go out after the last channel: their results are not counted. Then the report. A window without a
 * channel of its own repeats the last one: the phone may not have the band of any fixed channel.
 */
bool l1_sched_scan_frame(unsigned int bank) {
	static struct gsm_l1_channel last;
	struct gsm_l1_channel c[L1_SCAN_PER_FRAME];
	struct l1_mon_hist *read = &l1.hist[l1.frames % 3u];
	struct l1_mon_hist *pub = read; /* the new window's record takes the read one's place */
	unsigned int n = 0, at;
	bool done = false;

	for (unsigned int m = 0; m < L1_SCAN_PER_FRAME; m++) {
		int16_t level = l1_dsp_mon_level(L1_MON_REGION + m);

		if (read->scan_req[m] != UINT16_MAX)
			scan_measure(read->scan_req[m], read->gain[m], level);
		read->scan_req[m] = UINT16_MAX;
	}
	if (l1.scan_tail >= 2u) {
		if (!scan_report())
			return false;
		l1_publish_idle(bank);
		return true;
	}
	while (n < L1_SCAN_PER_FRAME && scan_next(&at, &done)) {
		struct l1hw_rf_channel ch = l1hw_rf_channel(at);

		last = c[n] = (struct gsm_l1_channel){.band = ch.band, .arfcn = ch.arfcn};
		pub->scan_req[n++] = (uint16_t)(at | (l1.scan_pass < L1_SCAN_SETTLE ? SCAN_EARLY : 0));
	}
	if (n == 0 && done)
		l1.scan_tail++;
	for (unsigned int k = n; k < L1_SCAN_PER_FRAME; k++)
		c[k] = last;
	for (unsigned int k = 0; k < L1_SCAN_PER_FRAME; k++)
		pub->gain[k] = l1_slots_neighbour(bank, k, c[k]);
	l1_publish_scan(bank);
	l1_dsp_mon_index(L1_MON_REGION);
	return true;
}

/* ---- FCCH and SCH ---- */

/* The FCCH result's start counts bits from the frame start: the burst's tick in its frame. */
static uint32_t fcch_burst_tick(uint16_t start) {
	return (start % 1250u) * TICKS_PER_BIT;
}

/*
 * Next frame's tick at which the frame after the FCCH burst starts: L1_FRAME_ADVANCE ticks
 * before the burst, as the stock's CORRECTION (T-EL71-IDLE: 0x10E7 for start 0x2E15, the stock
 * taking 6 off the start; gsm-l1.md fact 15).
 */
static uint16_t fcch_tick(uint16_t start) {
	int32_t t = (int32_t)fcch_burst_tick(start) - (int32_t)L1_FRAME_ADVANCE;

	return (uint16_t)(t < 0 ? t + (int32_t)L1HW_TPU_FRAME_TICKS : t);
}

/*
 * CORRECTION sets the length of the frame the TPU is in. Written once the frame has passed the
 * tick, it moves to the next frame instead (emulator tpu.c: a correction at or below the counter
 * is the next frame's), which would misplace the window by a frame. Within the margin the frame
 * is cut a whole frame later and the SCH is a FCCH period out (below).
 */
#define L1_CUT_MARGIN 8u

/* This frame's length, which the search's clock takes over. */
static void frame_ticks(uint32_t ticks) {
	l1.fc_length = ticks;
	l1_frame_length(ticks);
}

static bool cut_frame(uint32_t tick) {
	bool late = (uint32_t)l1hw_tpu_counter() + L1_CUT_MARGIN >= tick;

	frame_ticks(late ? tick + L1HW_TPU_FRAME_TICKS : tick);
	return late;
}

/*
 * The SCH burst comes a frame after the FCCH, at the same tick of the frame the result interrupt
 * is in -- when the DSP got its result out before that frame began. A burst late in the frame
 * may still be being decoded then, and the interrupt comes a frame later with the SCH gone by;
 * one that runs into the next frame, or starts within the cut's advance, always is. The next SCH is
 * ten frames after that one, eleven after a multiframe's last. The tries take the possibilities
 * in turn.
 */
#define L1_SCH_LATE_TICKS 7000u
#define L1_SCH_WAIT_FRAMES 9u /* interrupts from the cut to the next SCH's window */
#define L1_BURST_TICKS 1184u

/* 0: the SCH is in the next frame. */
static unsigned int sch_wait(uint16_t start) {
	uint32_t tick = fcch_burst_tick(start);

	if (tick >= L1_FRAME_ADVANCE && tick < L1_SCH_LATE_TICKS)
		return 0;
	bool gone = tick < L1_FRAME_ADVANCE || tick + L1_BURST_TICKS > L1HW_TPU_FRAME_TICKS;
	unsigned int way = gone ? 1u + l1.fc_tries % 2u : l1.fc_tries % 3u;

	return way ? L1_SCH_WAIT_FRAMES + way - 1u : 0;
}

struct sch_info {
	uint8_t bsic;
	uint32_t fn;
};

/* SCH data (gsm-l1-dsp.md fact 13; 3GPP TS 45.002 3.3.2.2.1). */
static struct sch_info sch_decode(uint32_t d) {
	uint32_t t3p = ((d >> 24) & 1u) | ((d >> 15) & 6u);
	uint16_t t1 = (uint16_t)(((d >> 23) & 1u) | ((d >> 7) & 0x1FEu) | ((d << 9) & 0x600u));
	uint8_t t2 = (uint8_t)((d >> 18) & 0x1Fu);
	uint8_t t3 = (uint8_t)(t3p * 10u + 1u);
	struct sch_info s;

	s.bsic = (uint8_t)((d >> 2) & 0x3Fu);
	s.fn = 51u * 26u * t1 + 51u * ((t3 + 26u - t2) % 26u) + t3;
	return s;
}

static void fbsb_conf(uint8_t result) {
	struct gsm_l1_msg conf;

	memset(&conf, 0, sizeof(conf));
	conf.type = GSM_L1_FBSB_CONF;
	conf.fbsb_conf.cell = l1.cell;
	conf.fbsb_conf.result = result;
	conf.fbsb_conf.bsic = l1.bsic;
	conf.fbsb_conf.fn = l1.fn;
	conf.fbsb_conf.freq_err = (int16_t)l1.fcch[4];
	(void)l1_ring_put(&l1.ind, &conf);
}

static void fbsb_fail(uint8_t result) {
	l1.mode = L1_MODE_IDLE;
	if (l1.ho.phase == L1_HO_SYNC) {
		l1_handover_failed();
		return;
	}
	fbsb_conf(result);
}

bool gsm_l1_camped(struct gsm_l1_channel *cell, uint8_t *bsic, uint32_t *fn, int16_t *freq_err) {
	if (l1.mode != L1_MODE_CAMP)
		return false;
	*cell = l1.cell;
	if (bsic)
		*bsic = l1.bsic;
	if (fn)
		*fn = l1.fn;
	if (freq_err)
		*freq_err = (int16_t)l1.fcch[4];
	return true;
}

/* A found FCCH's frequency word to the AFC loop; the AFCVAL written, or 0. */
static uint16_t afc_sync(int16_t freq) {
	uint16_t afc = l1_afc_sync(freq);

	if (afc) {
		l1hw_afc_set(afc & 0x7FFFu, true);
		l1.afc = afc;
	}
	return afc;
}

static void fc_command(unsigned int bank);

/* The next try, or the search's end with result (gsm-l1.md fact 33). */
static void fbsb_retry(unsigned int bank, uint8_t result, bool wait) {
	l1.fbsb_trace[l1.fc_tries].outcome = result;
	if (l1_fcch_over(&l1.fc_search, l1.fc_clock - l1.fc_waited) || l1.fc_tries + 1u >= L1_FBSB_TRIES) {
		fbsb_fail(result);
		return;
	}
	l1.fc_tries++;
	l1.fbsb_trace[l1.fc_tries].gain = l1_slots_receive_sync(bank, l1.cell);
	if (wait) {
		l1.fbsb = L1_FBSB_FC_PREP;
		l1.count = 1;
		l1_publish_fcch(bank, L1_FCCH_PREP);
		return;
	}
	l1_dsp_fcch_arm();
	l1.fc_sent = false;
	l1.fbsb = L1_FBSB_FC_WAIT_CMD;
	fc_command(bank);
}

/* FC_INIT, and the detection window once the DSP has taken it. */
static void fc_command(unsigned int bank) {
	const uint16_t init[] = {0, l1.fc_search.threshold, FC_HYST}; /* MODE, THRSH, HYST */

	if (!l1.fc_sent && l1_dsp_send(L1_CMD_FC_INIT, init, 3) == 0)
		l1.fc_sent = true;
	if (!l1.fc_sent || l1_dsp_pending()) {
		l1_publish_fcch(bank, L1_FCCH_HOLD);
		return;
	}
	(void)l1_dsp_reply();
	l1_publish_fcch(bank, L1_FCCH_START);
	l1.fbsb = L1_FBSB_FC_WAIT;
	l1.fc_frames = 0;
}

/* The SCH came out bad: the FCCH before it may still have been one (A0A6BB32). */
static void sch_retry(unsigned int bank, uint8_t result) {
	bool afc = l1_fcch_sch(&l1.fc_search, false) == L1_FCCH_AFC;

	if (afc)
		l1.fbsb_trace[l1.fc_tries].afc = afc_sync((int16_t)l1.fcch[4]);
	fbsb_retry(bank, result, afc);
}

void l1_sched_fbsb_frame(unsigned int bank) {
	bool late;

	l1.fc_clock += l1.fc_length;
	l1.fc_length = L1HW_TPU_FRAME_TICKS;
	if (l1.fbsb_timeout_frames-- == 0) {
		fbsb_fail(GSM_L1_FBSB_TIMEOUT);
		return;
	}
	switch (l1.fbsb) {
		case L1_FBSB_RF_QUIET:
			/* The receiver off first (the stock's BB_OFF before FC_INIT, gsm-l1-dsp.md fact 5):
			 * after a dedicated or the packet channel the DSP is still decoding there. */
			if (!l1.fc_sent && l1_dsp_send(L1_CMD_BB_OFF, NULL, 0) == 0)
				l1.fc_sent = true;
			l1_slots_rf_init(bank);
			l1_publish_quiet(bank);
			if (++l1.count >= 2 && (!l1.fc_sent || !l1_dsp_pending()))
				l1.fbsb = L1_FBSB_RF_INIT;
			return;
		case L1_FBSB_RF_INIT:
			l1_publish_rf_init(bank, true);
			l1.fbsb = L1_FBSB_FC_PREP;
			l1.count = 0;
			return;
		case L1_FBSB_FC_PREP:
			l1.fbsb_trace[l1.fc_tries].gain = l1_slots_receive_sync(bank, l1.cell);
			l1_publish_fcch(bank, L1_FCCH_PREP);
			if (++l1.count >= (l1.fc_tries ? L1_FCCH_WAIT_FRAMES : 2u)) {
				l1_dsp_fcch_arm();
				l1.fc_sent = false;
				l1.fbsb = L1_FBSB_FC_WAIT_CMD;
			}
			return;
		case L1_FBSB_FC_WAIT_CMD:
			l1_slots_receive_sync(bank, l1.cell);
			fc_command(bank);
			return;
		case L1_FBSB_FC_WAIT:
			l1.fc_frames++;
			if (l1.fc_frames == 1u)
				l1.fc_from = l1.fc_clock;
			if (l1_dsp_fcch_done(l1.fcch) && l1.fcch[0] == 2) {
				/* This frame ends where the SCH frame starts: the SCH window goes out
				 * now, for the frame that begins at the correction. */
				unsigned int wait = sch_wait(l1.fcch[1]);

				l1_fcch_found(&l1.fc_search, l1.fcch[2], (int16_t)l1.fcch[4],
				              l1.fc_from + (uint32_t)l1.fcch[1] * TICKS_PER_BIT);

				l1.fc_tick = fcch_tick(l1.fcch[1]);
				late = cut_frame(l1.fc_tick);
				l1.fbsb_trace[l1.fc_tries] = (struct gsm_l1_fbsb_trace){
					.start = l1.fcch[1], .tick = l1.fc_tick, .counter = l1hw_tpu_counter(),
					.late = late, .outcome = 0xFF, .gain = l1.fbsb_trace[l1.fc_tries].gain,
					.fc_quality = l1.fcch[2], .fc_freq = (int16_t)l1.fcch[4] };
				if (wait || late) {
					/* After a late cut the one missed started where the cut frame ends, a frame
					 * later than one gone by: the same wait. The FCCH job ends here so the
					 * equaliser's starts clean after the idle frames. */
					l1.sch_wait = wait ? wait : L1_SCH_WAIT_FRAMES;
					(void)l1_dsp_send(L1_CMD_BB_OFF, NULL, 0);
					l1.fbsb = L1_FBSB_SCH_WAIT;
					l1_publish_idle(bank);
					return;
				}
				l1_dsp_sch_arm();
				l1_publish_sch(bank);
				l1.count = 0; /* frames whole since the SCH burst's */
				l1.sch_reads = 0;
				l1.fbsb = L1_FBSB_SCH_RX;
				return;
			}
			if (l1.fc_frames < L1_FCCH_WINDOWS) {
				l1_publish_fcch(bank, L1_FCCH_HOLD);
				return;
			}
			if (l1.fc_frames == L1_FCCH_WINDOWS) { /* the last window runs now */
				l1_publish_fcch(bank, L1_FCCH_PREP);
				return;
			}
			l1_fcch_missed(&l1.fc_search);
			fbsb_retry(bank, GSM_L1_FBSB_NOT_FOUND, false);
			return;
		case L1_FBSB_SCH_WAIT:
			/* To the next SCH: the window goes out for the frame it is in. */
			l1.fc_waited += L1HW_TPU_FRAME_TICKS;
			if (--l1.sch_wait > 0) {
				l1_publish_idle(bank);
				return;
			}
			l1_slots_receive_sync(bank, l1.cell);
			l1_dsp_sch_arm();
			l1_publish_sch(bank);
			l1.count = 0;
			l1.sch_reads = 0;
			l1.fbsb = L1_FBSB_SCH_RX;
			return;
		case L1_FBSB_SCH_RX:
			/* The SCH burst's frame: once the DSP's job is over, it ends at the stock's boundary
			 * and the next frame is the one after the SCH. Until then the frames run on. */
			if (l1_dsp_sch_busy()) {
				l1_publish_idle(bank);
				l1.count++;
				return;
			}
			/* After a late cut the frame ends at that boundary of the next one. */
			if (cut_frame(L1_SCH_BOUNDARY))
				l1.count++;
			l1_publish_idle(bank);
			l1.fbsb = L1_FBSB_SCH_READ;
			return;
		case L1_FBSB_SCH_READ:
			if (l1.sch_reads++ == 0) {
				/* This frame runs to the stock's long boundary: the rest of the SCH frame
				 * and the whole frame after it, moved by the equaliser's position (word 103,
				 * there once the DSP's job is over, as the stock reads it: A0A6BC22). The
				 * decoded burst comes later, so the position is read here and kept. */
				l1.sch_position = (int16_t)l1hw_dsp_shared_get(L1_W_SCH_POSITION);
				frame_ticks(l1_after_sch_ticks(l1.sch_position));
			}
			l1_publish_idle(bank);
			/* The DSP decodes the burst in its own time: the stock reads the result a few
			 * frames after the window. */
			struct gsm_l1_fbsb_trace *tr = &l1.fbsb_trace[l1.fc_tries];
			bool done = l1_dsp_sch_done(l1.sch, &l1.sch_position);

			tr->count = l1.count;
			tr->reads = l1.sch_reads;
			memcpy(tr->result, l1.sch, sizeof(tr->result));
			tr->position = l1.sch_position;
			if (!done) {
				if (l1.sch_reads < 4u)
					return;
				sch_retry(bank, GSM_L1_FBSB_BAD_SCH);
				return;
			}
			struct sch_info s = sch_decode(l1.sch[2] | (uint32_t)l1.sch[3] << 16);
			bool good = l1.sch[1] == 0 && (l1.ho.phase != L1_HO_SYNC || s.bsic == l1.ho.bsic);

			if (good && l1_fcch_sch(&l1.fc_search, true) != L1_FCCH_CAMP) {
				l1.fbsb_trace[l1.fc_tries].afc = afc_sync((int16_t)l1.fcch[4]);
				fbsb_retry(bank, GSM_L1_FBSB_NOT_FOUND, true);
				return;
			}
			if (good) {
				l1.sch_tries++;
				l1.bsic = s.bsic;
				/* The first read is in the (count + 1)th frame after the SCH's, each further one
				 * a frame later; the block schedule counts from here. */
				l1.fn = s.fn + l1.count + l1.sch_reads;
				l1.have_fn = true;
				l1.ccch_mode = l1.fbsb_ccch_mode;
				l1.rx_bursts = 0;
				(void)l1_dsp_send(L1_CMD_BB_OFF, NULL, 0); /* the FCCH job ends here */
				l1_dsp_rearm_modulator(l1.cell.band);
				/* The accepted FCCH's frequency goes to the AFC too (A0A6BC22), then the idle
				 * camp's loop starts. */
				l1.fbsb_trace[l1.fc_tries].afc = afc_sync((int16_t)l1.fcch[4]);
				l1_camp();
				l1_afc_camp_start(l1.cell.band, l1.si3_period);
				l1.fbsb_trace[l1.fc_tries].outcome = GSM_L1_FBSB_OK;
				if (l1.ho.phase == L1_HO_SYNC)
					l1_handover_found();
				else
					fbsb_conf(GSM_L1_FBSB_OK);
				/* The frame after this one is the first the camp's schedule can plan for. */
				l1_publish_idle(bank);
				return;
			}
			sch_retry(bank, GSM_L1_FBSB_BAD_SCH);
			return;
	}
}

bool gsm_l1_can_probe(struct gsm_l1_channel target) {
	return l1_probe_allowed(target);
}

static bool probe_gap(void) {
	/* EL71 A098254C. Require >17 frames until the next job. T3=16
	 * is the last combined CCCH. Only take the DSP after its result,
	 * without touching an overlapping CBCH at 32 or a shifted TN. */
	unsigned t3 = l1.fn % 51u;
	if (t3 < 20 || t3 > 22 || l1.rx_fn != l1.fn - t3 + 16u ||
	    !l1.block_read || l1.rx_bursts || l1.cbch_shift || l1_dsp_pending())
		return false;
	uint32_t cb = l1.fn - t3 + 32u;
	return !l1.cbch_enabled || l1.cbch_tn || !l1_cbch_frame(cb, 32) ||
	       l1_cbch_skipped(cb, l1.cbch_skip_fn, l1.cbch_skip_pages);
}

bool l1_probe_frame(void) {
	static const uint16_t neighbour[] = {1, 0x73, 0x21};
	uint16_t result[5];

	if (l1.probe.phase == PROBE_QUEUED) {
		/* One complete CBCH schedule contains every eligible gap.
		 * An interruption is never evidence that a cell is absent. */
		if (!gsm_l1_can_probe(l1.probe.cell) || l1.frames - l1.probe.queued_frame >= 408u) {
			l1.probe.phase = PROBE_OFF;
			l1_probe_reply(l1.probe.cell, l1.probe.token, -1);
			return false;
		}
		if (!probe_gap())
			return false;
		/* EL71 A0A6C61A, A0A74E5E and A0A74E70. */
		l1_dsp_fcch_arm();
		l1hw_dsp_flags_set(0x80);
		if (l1_dsp_send(L1_CMD_FC_INIT, neighbour, 3) != 0)
			return false;
		l1.probe.age = l1.probe.windows = 0;
		l1.probe.carrier = -1;
		l1.block_read = false;
		memset(l1.hist, 0, sizeof(l1.hist));
		l1.probe.phase = PROBE_ARMED;
		unsigned bank = l1.bank ^= 1u;
		l1_slots_receive_sync(bank, l1.probe.cell);
		l1_publish_fcch(bank, L1_FCCH_PREP);
		return true;
	}
	if (l1.probe.phase == PROBE_CLEAR) {
		l1.probe.phase = PROBE_OFF;
		l1_probe_reply(l1.probe.cell, l1.probe.token, l1.probe.carrier);
		return false;
	}

	unsigned bank = l1.bank ^= 1u;
	l1.probe.age++;
	if (l1.probe.phase == PROBE_ARMED) {
		if (!l1_dsp_pending()) {
			(void)l1_dsp_reply();
			l1_slots_receive_sync(bank, l1.probe.cell);
			l1_publish_fcch(bank, L1_FCCH_START);
			l1.probe.phase = PROBE_LISTEN;
			return true;
		}
		if (l1.probe.age < 4) {
			l1_publish_fcch(bank, L1_FCCH_PREP);
			return true;
		}
	} else {
		/* A0A6C4DE polls up to twelve unsuccessful windows. Never
		 * correct the serving timebase or AFC on a tentative result. */
		l1.probe.carrier = l1_dsp_fcch_done(result) && (result[0] & 3u);
		if (!l1.probe.carrier && ++l1.probe.windows < 12) {
			l1_publish_fcch(bank, L1_FCCH_HOLD);
			return true;
		}
	}
	/* Group 6 clears FCON and RXON. Resume camp at the next INT0. */
	l1_publish_fcch(bank, L1_FCCH_PREP);
	l1.probe.phase = PROBE_CLEAR;
	return true;
}
