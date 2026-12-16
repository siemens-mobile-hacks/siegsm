/* SPDX-License-Identifier: MIT */
/*
 * The traffic channel: a full-rate channel on one timeslot of the serving cell (doc/hw/gsm-l1.md
 * fact 23, gsm-l1-dsp.md facts 34-37). As the stock runs it, the DSP carries the channel from one
 * TCH_26 command and the TPU frame is moved onto the timeslot (the frame that starts the channel
 * is made longer by it), so that the windows keep the positions they have on timeslot 0: the
 * receive, the transmit and the serving cell's monitor in every frame. Layer 1 moves the blocks
 * of the fast and slow associated control channels between the upper layers and the DSP's
 * buffers. The speech frames are the DSP's own: no audio path is on them yet.
 */
#include <string.h>

#include <hal/dsp.h>
#include <hal/tpu.h>
#include <platform/dsp.h>

#include "l1_internal.h"

#define MF         26u
#define SACCH_MF   104u /* the SACCH multiframe: four traffic multiframes */
#define BLOCK      4u
#define TS_TICKS   1250u
#define FACCH_FRAMES 8u /* a FACCH/F block takes half of each of eight frames */
#define SACCH_DL   12u /* the SACCH blocks' first frames (T3 of 104) */
#define SACCH_UL   37u

/* The channel's DSP work uses XRAM that FW89's DSP decoders use too (doc/hw/dsp-memory-map.md
 * fact 26): claimed while dm_tch, from before its TCH_26. Not in l1, which the start clears. */
static bool xram_claimed;
/* A reassignment updates dm_tn before the previous frame offset is undone. */
static uint8_t frame_tn;

static void tch_xram(bool claim) {
	if (claim == xram_claimed)
		return;
	xram_claimed = claim;
	if (claim)
		dsp_xram_claim();
	else
		dsp_xram_release();
}

void l1_tch_xram_release(void) {
	tch_xram(false);
}

static void dl_ind(uint8_t link_id, uint32_t fn, const uint8_t block[GSM_L1_BLOCK_BYTES], bool bad) {
	struct gsm_l1_msg ind;

	memset(&ind, 0, sizeof(ind));
	ind.type = GSM_L1_DATA_IND;
	ind.data_ind.cell = l1.dm_carrier;
	ind.data_ind.chan_nr = l1.dm_chan_nr;
	ind.data_ind.link_id = link_id;
	ind.data_ind.fn = fn;
	l1_read_burst_level();
	ind.data_ind.rx_level = l1.rxlev;
	ind.data_ind.fire_crc = bad ? GSM_L1_CRC_BAD : GSM_L1_CRC_OK;
	memcpy(ind.data_ind.block, block, GSM_L1_BLOCK_BYTES);
	(void)l1_ring_put(&l1.ind, &ind);
}

/* A downlink block of the DSP's two (gsm-l1-dsp.md fact 36): its status says whether one is
 * there; it is taken with the value 3. */
static bool dl_block(unsigned int status_word, unsigned int base, unsigned int type, uint8_t block[GSM_L1_BLOCK_BYTES],
                     bool *bad) {
	uint16_t status = hal_dsp_shared_get(status_word);

	if ((status & 0x0Fu) != type)
		return false;
	l1_dsp_tch_dl(block, base);
	hal_dsp_shared_set(status_word, 3);
	*bad = (status & 0x02u) != 0;
	return true;
}

static void downlink(uint32_t next) {
	uint8_t block[GSM_L1_BLOCK_BYTES];
	bool bad;

	if (dl_block(L1_W_TCH_DL_FACCH, 0x144u, 1u, block, &bad)) {
		dl_ind(0, l1.fn, block, bad);
		l1.tch_stat.facch_rx++;
		l1.tch_stat.bad += bad;
		l1.block_read = true; /* the DSP is between blocks here (gsm-l1-dsp.md fact 30) */
	}
	/* The block is read in the frames after its fourth burst; the stock reads it once a period. */
	if (next % SACCH_MF >= SACCH_DL + BLOCK && next % SACCH_MF < SACCH_DL + 4u * BLOCK &&
	    dl_block(L1_W_TCH_DL_SACCH, 0x152u, 0u, block, &bad)) {
		dl_ind(GSM_L1_LINK_SACCH, next - next % SACCH_MF + SACCH_DL, block, bad);
		l1.tch_stat.sacch_rx++;
		l1.tch_stat.bad += bad;
	}
}

void uplink_tch(void) {
	uint32_t next = l1.fn + 1u;

	/* The blocks sent are confirmed in l1_camp_frame_start, as the SDCCH's. */
	if (l1.tx_dcch.pending && !l1.tx_dcch.active) {
		l1_dsp_tch_ul(l1.tx_dcch.block, L1_W_TCH_UL_FACCH);
		l1_dsp_tch_facch_go();
		l1_block_started(&l1.tx_dcch, next + FACCH_FRAMES);
		l1.tch_stat.facch_tx++;
	}
	/* The SACCH block goes to its buffer in the frame before its first burst; one asked for later
	 * waits for the next period. */
	if (l1.tx_acch.pending && !l1.tx_acch.active && l1.fn % SACCH_MF == SACCH_UL - 1u) {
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
	tch_xram(l1.dm_tch);
	if (!l1.dm_tch)
		return;
	if (l1.tch_restart) {
		if (!l1.dsp_ready || l1_dsp_pending() || l1_dsp_tch26(l1.dm_tsc, l1.fn + 1u, l1.tch_type) != 0)
			return;
		l1.tch_restart = false;
	} else if (l1.tch_phase == 1u) {
		if (!l1.dsp_ready || l1_dsp_pending() || l1_dsp_tch26(l1.dm_tsc, l1.fn + 1u, l1.tch_type) != 0)
			return;
		l1.tch_phase = 2;
		l1.tch_stat.fn = l1.fn + 1u;
		l1.tx_dcch.active = l1.tx_acch.active = false;
		/* The frame starting now runs to the end of its timeslot tn: the next interrupt is the
		 * timeslot's frame. */
		frame_tn = l1.dm_tn;
		hal_tpu_frame_ticks(HAL_TPU_FRAME_TICKS + TS_TICKS * frame_tn);
	} else if (l1.tch_phase == 3u) {
		/* The frame runs on to timeslot 0 of the frame after the next, which the next interrupt
		 * starts: that frame is the one skipped. */
		hal_tpu_frame_ticks(HAL_TPU_FRAME_TICKS + TS_TICKS * (8u - frame_tn));
		l1.fn++;
		l1.tch_phase = l1.tch_again ? 1u : 0u;
		l1.tch_again = false;
		l1.dm_tch = l1.tch_phase != 0u;
	}
}

/*
 * The mid-frame step, once the frame's bursts are decoded: the downlink blocks, the uplink ones
 * and the next frame's window: the receive, the transmit and the monitor of every traffic frame.
 * While the channel starts or ends (the DSP not yet on it, or off it) the window is empty.
 */
bool l1_tch_frame_step(unsigned int bank) {
	uint32_t next = l1.fn + 1u;
	struct l1_mon_hist *hist = &l1.hist[l1.frames % 3u];
	bool on = l1.tch_phase == 2u;
	struct l1_win *w = l1_win_begin();

	uplink_tch();
	if (on)
		downlink(next);
	(void)l1_cipher_poll();
	l1_read_monitors(hist);
	memset(hist, 0, sizeof(*hist));
	l1_win_frame(w);
	if (on) {
		l1_slots_receive(bank, l1.dm_carrier, l1_agc_gain(l1.dm_carrier));
		l1_win_rx(w);
		l1_slots_transmit(bank, l1.dm_carrier);
		if (l1_tx_window(l1.dm_carrier))
			l1_win_tx(w, l1.dm_carrier.band == GSM_L1_BAND_DCS1800, l1.dm_ta, true);
		l1_slots_monitor(bank, l1.dm_carrier);
		l1_win_monitor(w);
		hist->serving = true;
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
	l1.tch_again = l1.tch_restart = false;
	tch_xram(false);
	if (!l1.dm_tch)
		return;
	if (l1.tch_phase == 2u)
		(void)l1_dsp_send(L1_CMD_IDLE, NULL, 0);
	if (l1.tch_phase >= 2u) {
		hal_tpu_frame_ticks(HAL_TPU_FRAME_TICKS + TS_TICKS * (8u - frame_tn));
		l1.fn++;
	}
	l1.dm_tch = false;
	l1.tch_phase = 0;
}
