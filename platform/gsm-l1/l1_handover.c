/* SPDX-License-Identifier: MIT */
/*
 * A handover to another cell and the way back (TS 44.018 3.4.4; doc/hw/gsm-l1.md "Handover"): the
 * channel is left, the new cell's FCCH and SCH give its frames, and the old cell's are kept count
 * of all the while, so that the phone is back on them without another search.
 */
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_internal.h"

#define FRAME       L1HW_TPU_FRAME_TICKS
#define STOP_FRAMES 30u /* as a reset's: without a block by then the channel ends anyway */
#define ACCESSES    4u
#define ACCESS_MAX  217u /* a second: past both T3124 without an answer nothing goes out any more */

/* The cell left, and the start of one of its frames. */
static struct {
	uint32_t clock, fn;
	uint16_t afc;
	struct gsm_l1_channel cell;
	uint8_t bsic, tsc, rxlev, ccch_mode, page_mode, si3_period, si3_combined;
	bool pwrc, dtx_full, dtx_half;
	bool cbch_enabled, cbch_reserved;
	uint8_t cbch_tsc, cbch_tn, cbch_period, cbch_combined;
	uint16_t cbch_protected_mf, paging_block, paging_extended;
} old;

static void tell(struct gsm_l1_msg *ind, enum gsm_l1_handover_event event) {
	ind->type = GSM_L1_HANDOVER_IND;
	ind->handover_ind.event = event;
	(void)l1_ring_put(&l1.ind, ind);
}

static void write_afc(uint16_t afc) {
	if (!afc)
		return;
	l1hw_afc_set(afc & 0x7FFFu, true);
	l1.afc = afc;
}

void l1_handover_end(void) {
	l1.ho.phase = L1_HO_OFF;
	l1.ho.access = L1_ACCESS_OFF;
}

static void start(const struct gsm_l1_msg *m) {
	if (l1.mode != L1_MODE_CAMP || !l1.have_fn || !l1.dm || l1.ho.phase != L1_HO_OFF) {
		struct gsm_l1_msg ind = {0};

		tell(&ind, GSM_L1_HANDOVER_FAILED);
		return;
	}
	l1.ho.phase = L1_HO_LEAVING;
	l1.ho.cell = m->handover.cell;
	l1.ho.bsic = m->handover.bsic;
	l1.ho.timeout_frames = m->handover.timeout_frames;
	l1.ho.frames = 0;
	l1.block_read = false;
}

void l1_handover_apply(const struct gsm_l1_msg *m) {
	switch (m->handover.step) {
	case GSM_L1_HANDOVER_SYNC:
		start(m);
		break;
	case GSM_L1_HANDOVER_ACCESS:
		if (l1.ho.phase != L1_HO_ON || l1.dm)
			break;
		l1.ho.access = L1_ACCESS_ON;
		l1.ho.reference = m->handover.reference;
		l1.ho.until_advance = m->handover.until_advance;
		l1.ho.bursts = 0;
		break;
	case GSM_L1_HANDOVER_ADVANCE:
		if (l1.ho.phase != L1_HO_ON || !l1.dm)
			break;
		l1.ho.access = L1_ACCESS_OFF;
		l1.dm_ta = l1.ta_order = m->handover.timing_advance > 63 ? 63 : m->handover.timing_advance;
		break;
	case GSM_L1_HANDOVER_KEEP:
		if (l1.ho.phase == L1_HO_ON)
			l1_handover_end();
		break;
	case GSM_L1_HANDOVER_RETURN:
		if (l1.ho.phase != L1_HO_SYNC && l1.ho.phase != L1_HO_ON)
			break;
		l1.ho.phase = L1_HO_RETURNING;
		l1.ho.access = L1_ACCESS_MUTE;
		l1.ho.frames = 0;
		l1.block_read = false;
		break;
	default:
		break;
	}
}

/* Where the DSP takes the end of what it does (gsm-l1-dsp.md fact 30): a traffic channel at once,
 * another right after a block. The frame must be a whole one, for a traffic channel's own shift. */
static bool can_stop(void) {
	if (l1.shift_frame == l1.frames)
		return false;
	if (++l1.ho.frames > STOP_FRAMES || l1.mode != L1_MODE_CAMP || !l1.dm)
		return true;
	return l1.dm_tch ? !l1_dsp_pending() : l1.block_read;
}

static void leave(void) {
	struct gsm_l1_channel cell = l1.ho.cell;
	uint8_t bsic = l1.ho.bsic;
	uint16_t frames = l1.ho.timeout_frames;

	old.cell = l1.cell;
	old.bsic = l1.bsic;
	old.tsc = l1.tsc;
	old.rxlev = l1.rxlev;
	old.ccch_mode = l1.ccch_mode;
	old.page_mode = l1.page_mode;
	old.si3_period = l1.si3_period;
	old.si3_combined = l1.si3_combined;
	old.pwrc = l1.pwrc;
	old.dtx_full = l1.dtx_full;
	old.dtx_half = l1.dtx_half;
	old.cbch_enabled = l1.cbch_enabled;
	old.cbch_reserved = l1.cbch_reserved;
	old.cbch_tsc = l1.cbch_tsc;
	old.cbch_tn = l1.cbch_tn;
	old.cbch_period = l1.cbch_period;
	old.cbch_combined = l1.cbch_combined;
	old.cbch_protected_mf = l1.cbch_protected_mf;
	old.paging_block = l1.paging_block;
	old.paging_extended = l1.paging_extended;
	old.afc = l1.afc;
	l1_to_idle();
	/* A traffic channel has set this frame to end on timeslot 0, a frame on. */
	old.clock = l1.clock + l1.frame_len;
	old.fn = l1.fn + 1u;
	l1_publish_idle(l1.bank ^= 1u);

	l1.cell = cell;
	l1.ho.bsic = bsic;
	l1.ho.phase = L1_HO_SYNC;
	l1.fbsb_ccch_mode = GSM_L1_CCCH_NONE;
	l1.fbsb_timeout_frames = frames;
	write_afc(l1_afc_handover_start(cell.band));
	l1_fbsb_begin();
}

static void return_to_old(void) {
	l1_tch_cut();
	l1.frame_tn = 0; /* the saved cell's clock below replaces this frame */
	l1_to_idle();
	uint32_t passed = l1.clock - old.clock, into = passed % FRAME;
	uint32_t length = into ? 2u * FRAME - into : FRAME;

	l1_frame_shift(length);
	l1.fn = old.fn + (passed + length) / FRAME - 1u;
	l1.have_fn = true;
	(void)l1_dsp_send(L1_CMD_BB_OFF, NULL, 0);

	l1.cell = old.cell;
	l1.bsic = old.bsic;
	l1.rxlev = old.rxlev;
	l1.ccch_mode = old.ccch_mode;
	l1.page_mode = old.page_mode;
	l1.si3_period = old.si3_period;
	l1.si3_combined = old.si3_combined;
	l1.pwrc = old.pwrc;
	l1.dtx_full = old.dtx_full;
	l1.dtx_half = old.dtx_half;
	l1.cbch_enabled = old.cbch_enabled;
	l1.cbch_reserved = old.cbch_reserved;
	l1.cbch_tsc = old.cbch_tsc;
	l1.cbch_tn = old.cbch_tn;
	l1.cbch_period = old.cbch_period;
	l1.cbch_combined = old.cbch_combined;
	l1.cbch_protected_mf = old.cbch_protected_mf;
	l1.paging_block = old.paging_block;
	l1.paging_extended = old.paging_extended;
	l1.rx_bursts = 0;
	uint16_t afc = l1_afc_handover_return();

	write_afc(afc ? afc : old.afc);
	l1_dsp_rearm_modulator(old.cell.band);
	l1_camp();
	l1.tsc = old.tsc;
	/* The search may have been stopped with the receiver just reset. */
	l1.drx_wake = 2;
}

void l1_handover_frame(void) {
	if (!l1_handover_waits() || !can_stop())
		return;
	if (l1.ho.phase == L1_HO_LEAVING)
		leave();
	else
		return_to_old();
}

void l1_handover_failed(void) {
	struct gsm_l1_msg ind = {0};

	tell(&ind, GSM_L1_HANDOVER_FAILED);
}

/* The frame that runs is l1.fn and ends where one of the new cell's starts. */
void l1_handover_found(void) {
	struct gsm_l1_msg ind = {0};
	uint32_t passed = l1.clock + l1.frame_len - old.clock;
	uint32_t then = old.fn + passed / FRAME;

	l1.ho.phase = L1_HO_ON;
	ind.handover_ind.fn = l1.fn;
	ind.handover_ind.ticks = (uint16_t)(passed % FRAME);
	ind.handover_ind.frames =
	        (l1.fn + 1u + GSM_L1_HYPERFRAME - then % GSM_L1_HYPERFRAME) % GSM_L1_HYPERFRAME;
	tell(&ind, GSM_L1_HANDOVER_FOUND);
}

bool l1_handover_access(void) {
	struct gsm_l1_msg ind = {0};

	if (l1.ho.access != L1_ACCESS_ON)
		return false;
	if (l1.ho.bursts == ACCESS_MAX) {
		l1.ho.access = L1_ACCESS_MUTE;
		return false;
	}
	l1_dsp_rach_words(l1.ho.reference, l1.bsic);
	if (l1.ho.bursts++ == 0)
		tell(&ind, GSM_L1_HANDOVER_STARTED);
	if (!l1.ho.until_advance && l1.ho.bursts == ACCESSES) {
		l1.ho.access = L1_ACCESS_OFF;
		tell(&ind, GSM_L1_HANDOVER_SENT);
	}
	return true;
}
