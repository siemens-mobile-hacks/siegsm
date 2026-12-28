/* SPDX-License-Identifier: MIT */
/*
 * The frame scheduler: the TPU's frame interrupt runs one step per TDMA frame (l1_sched_frame),
 * taking the thread side's requests, running the mode's step for the frame that just started and
 * publishing the next frame's window (doc/hw/gsm-l1.md facts 6, 10, 19).
 */
#include <string.h>

#include <siegsm/port/l1hw.h>
#include <siegsm/port/os.h>

#include "l1_afc.h"
#include "l1_internal.h"
#include "l1_level.h"

struct l1_sched_state l1;

_Static_assert((int)GSM_L1_BAND_GSM900 == L1HW_RF_GSM900 && (int)GSM_L1_BAND_DCS1800 == L1HW_RF_DCS1800 &&
		       (int)GSM_L1_BAND_PCS1900 == L1HW_RF_PCS1900 && (int)GSM_L1_BAND_GSM850 == L1HW_RF_GSM850,
        "the bands are the RF scan table's");

/* ---- rings ---- */

/* One core: the slot is copied before the index is published, the barrier keeps the compiler
 * from moving the copy after the store. */
#define L1_BARRIER() __asm__ volatile("" : : : "memory")

bool l1_ring_put(struct l1_ring *r, const struct gsm_l1_msg *m) {
	unsigned int head = r->head;
	unsigned int next = head + 1 == r->size ? 0 : head + 1;

	if (next == r->tail)
		return false;
	r->slot[head] = *m;
	L1_BARRIER();
	r->head = next;
	return true;
}

bool l1_ring_get(struct l1_ring *r, struct gsm_l1_msg *m) {
	unsigned int tail = r->tail;

	if (tail == r->head)
		return false;
	*m = r->slot[tail];
	L1_BARRIER();
	r->tail = tail + 1 == r->size ? 0 : tail + 1;
	return true;
}

/* ---- helpers ---- */

/*
 * RXLEV of a monitor level, the DSP's quarter dB (gsm-l1-dsp.md fact 12). Provisional until the
 * calibration blocks are read (gsm-l1-calibration.md facts 3, 5): the emulator's only signal,
 * −60 dBm, reads l1hw_rf_level_ref at the start-up gain, and a quarter dB of signal moves the
 * level by one.
 */
uint8_t l1_rxlev_of(int16_t level) {
	int32_t rxlev;

	if (level <= 0)
		return 0;
	rxlev = 50 - (l1hw_rf_level_ref() - level) / 4;
	if (rxlev < 0)
		return 0;
	if (rxlev > 63)
		return 63;
	return (uint8_t)rxlev;
}

/* ---- requests ---- */

/* The start value with the output on, as the stock writes it at start and before each search. */
static void afc_start(void) {
	uint16_t v = l1_afc_start();

	l1hw_afc_set(v, true);
	l1.afc = v | 0x8000u;
}

/* A confirmation carries the current channel number. A block of the
 * previous channel must never complete under a replacement identity. */
static void clear_dedicated_blocks(void) {
	l1.tch_sacch_started = false;
	l1.tx_dcch = (struct l1_tx_slot){0};
	l1.tx_acch = (struct l1_tx_slot){0};
	l1.old_reports = 0;
}

/* Back to idle: the dedicated channel and the queued bursts are dropped, and a scan in
 * progress is reported as far as it got. */
void l1_to_idle(void) {
	l1_handover_end();
	if (l1.probe.phase == PROBE_QUEUED)
		l1_probe_reply(l1.probe.cell, l1.probe.token, -1);
	l1.probe.phase = PROBE_OFF;
	if (l1.mode == L1_MODE_SCAN)
		l1_flush_scan();
	if (l1.dm)
		l1_clear_neighbours();
	l1.dm = false;
	l1.freq_pending = false;
	l1_tch_off();
	l1.dm_ta = l1.ta_order = 0;
	l1.pdch_ta_valid = false;
	l1_ptcch_set(&l1.ptcch, GSM_L1_PDCH_TAI_NONE, 0, false);
	clear_dedicated_blocks();
	l1_cancel_rach();
	l1.afc_access = false;
	l1_pdch_reset();
	l1.cbch_enabled = l1.cbch_reserved = l1.cbch_selected = false;
	l1.cbch_period = l1.si3_period = 0;
	l1.pwrc = l1.dtx_full = l1.dtx_half = false;
	l1.page_mode = L1_PAGE_NORMAL;
	l1.drx_wake = l1.drx_monitors = l1.drx_dsp = 0;
	l1.drx_measured = false;
	l1.idle_frames = 0;
	/* Between two paging blocks the receiver is off already: the rest goes on. */
	l1.idle_rest = l1.rf_off;
	l1.drx_dsp = l1.rf_off;
	l1.grant_wait = 0;
	l1.mode = L1_MODE_IDLE;
}

void l1_fbsb_begin(void) {
	l1.fc_tries = 0;
	l1_fcch_start(&l1.fc_search);
	l1.fc_clock = 0;
	l1.fc_length = 0;
	memset(l1.fbsb_trace, 0, sizeof(l1.fbsb_trace));
	l1.sch_tries = 0;
	l1.count = 0;
	l1.have_fn = false;
	l1.fc_sent = false;
	l1.fbsb = L1_FBSB_RF_QUIET;
	l1.mode = L1_MODE_FBSB;
}

void l1_sched_apply(struct gsm_l1_msg *m) {
	struct gsm_l1_msg conf;

	memset(&conf, 0, sizeof(conf));
	switch (m->type) {
		case GSM_L1_RESET_REQ:
			/* The channel keeps running until a block is read, and the DSP is stopped right
			 * after that (l1_sched_frame), where the stock stops it: BB_OFF in the transmit state
			 * the DSP keeps after a block, during a decode, long after a block or waiting for a
			 * block's first burst crashed it (gsm-l1-dsp.md fact 30), and the frequency search that
			 * follows found nothing for good. Requests wait, so the FBSB_REQ that comes next is
			 * applied once the layer is idle (applied earlier, the search ran before the channel
			 * was released, traced). A TPU restart instead did not help (fact 30). */
			l1.block_read = false;
			l1.reset_conf = true;
			l1.reset_wait = 1;
			l1.reset_frames = 0;
			break;
		case GSM_L1_PM_REQ:
			l1_to_idle();
			l1.scan_bands = m->pm_req.band == GSM_L1_BAND_ANY ? 0 : (uint8_t)(1u << m->pm_req.band);
			if (l1.scan_bands) {
				unsigned int i = l1hw_rf_index(m->pm_req.band, m->pm_req.from);
				l1.scan_from = i;
				l1.scan_to = i;
				/* to the index of the last channel <= to */
				for (unsigned int j = i; j < L1HW_RF_CHANNELS; j++) {
					struct l1hw_rf_channel c = l1hw_rf_channel(j);
					if (c.band != m->pm_req.band || c.arfcn > m->pm_req.to)
						break;
					l1.scan_to = j + 1;
				}
			} else {
				l1.scan_from = 0;
				l1.scan_to = L1HW_RF_CHANNELS;
			}
			l1_sched_scan_start();
			l1hw_dsp_shared_fill(L1_W_MON_VALUES, UINT16_MAX, 8);
			l1.scan_ind.type = GSM_L1_PM_IND;
			l1.scan_ind.flags = 0;
			l1.scan_ind.pm_ind.n = 0;
			l1_dsp_mon_index(4);
			l1.mode = L1_MODE_SCAN;
			break;
		case GSM_L1_FBSB_REQ:
			if (m->fbsb_req.probe_token) {
				if (l1.probe.phase != PROBE_OFF || !l1_probe_allowed(m->fbsb_req.cell)) {
					l1_probe_reply(m->fbsb_req.cell, m->fbsb_req.probe_token, -1);
					break;
				}
				l1.probe.phase = PROBE_QUEUED;
				l1.probe.cell = m->fbsb_req.cell;
				l1.probe.token = m->fbsb_req.probe_token;
				l1.probe.queued_frame = l1.frames;
				break;
			}
			l1_to_idle();
			l1.cell = m->fbsb_req.cell;
			l1.fbsb_ccch_mode = m->fbsb_req.ccch_mode;
			l1.fbsb_timeout_frames = m->fbsb_req.timeout_frames ? m->fbsb_req.timeout_frames : 20000u;
			if (l1.fbsb_timeout_frames < L1_FBSB_FRAMES)
				l1.fbsb_timeout_frames = L1_FBSB_FRAMES;
			l1_afc_search_start(l1.cell.band);
			afc_start();
			l1_fbsb_begin();
			break;
		case GSM_L1_CBCH_REQ:
			if (l1.mode == L1_MODE_CAMP && l1.cell.arfcn == m->cbch.cell.arfcn &&
			    l1.cell.band == m->cbch.cell.band) {
				if (m->cbch.paging_update) {
					l1.cbch_period = m->cbch.period;
					l1.cbch_combined = m->cbch.combined;
					l1.cbch_protected_mf = m->cbch.protected_mf;
					l1.paging_block = m->cbch.paging_block;
					l1.paging_extended = m->cbch.paging_extended;
					break;
				}
				if (m->cbch.skip_fn) {
					if (l1.cbch_tn == m->cbch.tn && l1.cbch_tsc == m->cbch.tsc &&
					    m->cbch.skip_pages < 15) {
						l1.cbch_skip_fn = m->cbch.skip_fn;
						l1.cbch_skip_pages = m->cbch.skip_pages;
					}
					break;
				}
				l1.cbch_skip_fn = 0;
				l1.cbch_enabled = m->cbch.enabled && m->cbch.tsc < 8 && m->cbch.tn < 4;
				l1.cbch_tn = m->cbch.tn;
				l1.cbch_selected = false;
				l1.cbch_tsc = m->cbch.tsc;
			}
			break;
		case GSM_L1_CCCH_MODE_REQ:
			l1.ccch_mode = m->ccch_mode.mode;
			break;
		case GSM_L1_RACH_REQ:
			if (l1.mode != L1_MODE_CAMP || !l1.have_fn || l1.dm || l1_handover_between())
				break;
			if (l1.rach_pending) {
				/* A circuit request takes precedence over packet access. */
				if (!l1_packet_ra(l1.rach_ra) || l1_packet_ra(m->rach_req.ra))
					break;
				l1_cancel_rach();
			}
			l1.rach_ra = m->rach_req.ra;
			/* The request is taken at a frame start; the earliest burst is the frame being
			 * published. L1CTL's offset counts from the frame that starts then, and a
			 * burst never goes out in a frame TS0's uplink reserves for a dedicated
			 * channel. */
			l1.rach_fn = l1.fn + 1u + m->rach_req.offset;
			while (!l1_rach_frame_ok(l1.rach_fn))
				l1.rach_fn++;
			l1.rach_pending = true;
			break;
		case GSM_L1_DM_EST_REQ: {
			uint8_t nr = m->dm_est.chan_nr;

			if (l1.mode != L1_MODE_CAMP || !l1.have_fn)
				break;
			/* A speech channel on timeslot nr & 7. One asked for again while it runs (a channel mode modify)
			 * takes the command once more; on another timeslot (a reassignment) the frame goes
			 * back first and the new channel starts from there (l1_tch_frame_start). */
			bool tch = gsm_l1_traffic(nr);
			uint8_t tn = nr & 7u;
			bool again = tch && l1.dm_tch && l1.tch_phase == 2u;

			/* The frame step moves directly from the old traffic slot to the SDCCH. */
			if (!tch && l1.dm_tch)
				l1_tch_cut();
			if (again && tn != l1.dm_tn)
				l1_tch_release();
			if (tch && l1.tch_phase == 3u)
				l1.tch_again = true;
			if (tch && !(again && tn == l1.dm_tn)) {
				memset(&l1.tch_stat, 0, sizeof(l1.tch_stat));
				if (!l1.tch_again)
					l1.tch_phase = 1;
			}
			l1.tch_restart = again && tn == l1.dm_tn;
			l1.dm_tch = tch;
			l1.tch_type = gsm_l1_channel_type(nr, m->dm_est.tch_mode);
			l1.dm_tn = tn;
			/* TS 48.058 channel number: bits 0..2 are the timeslot. */
			l1.dm_sdcch8 = (nr & 0xC0u) == 0x40u;
			l1.dm_sub = (nr >> 3) & (l1.dm_sdcch8 ? 7u : 3u);
			/* A queued retry would claim the uplink during SABM. */
			l1_cancel_rach();
			l1.dedicated = m->dm_est.assignment;
			l1_call_gain_start(l1_assigned_carrier(&l1.dedicated, l1.cell, l1.fn + 1u));
			l1.freq_pending = false;
			l1_timing_channel_restart();
			l1.dm_chan_nr = nr;
			l1.dm_tsc = m->dm_est.tsc & 7u;
			/* PARAM_REQ already supplied this assignment's TA and power. */
			l1.dm_cipher = m->dm_est.cipher;
			memcpy(l1.dm_key, m->dm_est.key, GSM_L1_KEY_BYTES);
			if (l1.dm_cipher)
				l1_cipher_key(l1.dm_cipher, l1.dm_key, m->dm_est.key_len);
			clear_dedicated_blocks();
			l1_clear_neighbours();
			l1.dm = true;
			l1.afc_access = false;
			l1_tx_dm_start();
			/* The receive of the cell's common channels ends here, as the stock's does once it
			 * has the assignment (T-EL71-IDLE 8.2890 s, before the channel's first receive at
			 * 8.3352 s); the channel's receives follow at the mid-frame interrupt. */
			(void)l1_dsp_send(L1_CMD_BB_OFF, NULL, 0);
			break;
		}
		case GSM_L1_TCH_MODE_REQ: {
			uint8_t type = gsm_l1_channel_type(l1.dm_chan_nr, m->tch_mode);
			if (type && l1.dm && l1.dm_tch && l1.tch_type != type) {
				l1.tch_type = type;
				if (l1.tch_phase == 2u)
					l1.tch_restart = true;
			}
			break;
		}
		case GSM_L1_DM_FREQ_REQ:
			if (l1.dm) {
				l1.pending_freq = m->dm_freq.assignment;
				l1.freq_tsc = m->dm_freq.tsc & 7u;
				l1.freq_fn = m->dm_freq.fn;
				l1.freq_pending = true;
			}
			break;
		case GSM_L1_DM_REL_REQ:
			l1_handover_end();
			l1.freq_pending = false;
			l1.afc_access = false;
			if (!l1_packet_ra(l1.rach_ra))
				l1_cancel_rach();
			/* End the SDCCH before resuming common-channel reads. TCH uses IDLE
			 * in l1_tch_release() instead (gsm-l1-dsp.md facts 44, 46). */
			if (l1.dm && !l1.dm_tch)
				(void)l1_dsp_send(L1_CMD_BB_OFF, NULL, 0);
			if (l1.dm) {
				l1_clear_neighbours();
				l1_camp_gain_start();
			}
			l1.dm = false;
			l1_tch_release();
			clear_dedicated_blocks();
			l1.dm_ta = l1.ta_order = 0;
			l1.dm_cipher = 0;
			break;
		case GSM_L1_DATA_REQ:
			l1_queue_data(m);
			break;
		case GSM_L1_PARAM_REQ:
			l1_tx_param(m->param.tx_power, m->param.timing_advance);
			break;
		case GSM_L1_PDCH_PARAM_REQ:
			l1_pdch_apply(m);
			break;
		case GSM_L1_CRYPTO_REQ:
			l1.dm_cipher = m->crypto.algo;
			if (m->crypto.key_len)
				memcpy(l1.dm_key, m->crypto.key, GSM_L1_KEY_BYTES);
			/* "Off" is a command too: the DSP goes on ciphering until it has one (fact 66). */
			l1_cipher_key(l1.dm_cipher, l1.dm_key, m->crypto.key_len);
			break;
		case GSM_L1_PDCH_REQ:
		case GSM_L1_PDCH_UL_REQ:
			if (l1.mode == L1_MODE_CAMP && l1.have_fn && !l1_handover_between())
				l1_pdch_apply(m);
			break;
		case GSM_L1_NEIGH_PM_REQ:
			l1_set_neighbours(m);
			break;
		case GSM_L1_HANDOVER_REQ:
			l1_handover_apply(m);
			break;
		default:
			break;
	}
}

/* ---- the frame interrupt ---- */

static unsigned int boot_frames;
static enum l1hw_cpu_level cpu_held, cpu_lifted;

/* The scan, the synchronisation and a dedicated or packet channel keep the idle clock up (D70);
 * the camp's idle frames don't, as on the stock (doc/hw/clocks.md fact 18). A dedicated or packet
 * channel also lifts a 52 MHz cap to 104: at 52 the emulator's GPRS after a call failed on every
 * board (D70, 2026-12-11; the owner: "lift the cap for radio/data too"). The SGOLD stocks run at 104
 * whenever the radio does and only divide in waits, so there the cap is lifted all the time it is on. */
static void cpu_hold(void) {
	bool channel = l1.mode == L1_MODE_CAMP && (l1.dm || l1.pdch_tn != GSM_L1_PDCH_NONE);
	bool busy = l1.probe.phase > PROBE_QUEUED || l1.mode == L1_MODE_SCAN || l1.mode == L1_MODE_FBSB || channel;
	enum l1hw_cpu_level want = busy ? L1HW_CPU_52M : L1HW_CPU_LOW;
	enum l1hw_cpu_level lift = channel || L1_CPU_FULL_ON_AIR ? L1HW_CPU_104M : L1HW_CPU_LOW;

	if (want != cpu_held) {
		cpu_held = want;
		l1hw_cpu_request(L1HW_CPU_L1, want);
	}
	if (lift != cpu_lifted) {
		cpu_lifted = lift;
		l1hw_cpu_request(L1HW_CPU_RADIO, lift);
	}
}

static void on_frame(int irq, void *arg) {
	(void)irq;
	(void)arg;
	l1_sched_frame();
	cpu_hold();
}

/* The AFC's state, and for 0x0F and 0x11 whether this frame is its update's (gsm-l1-rf.md fact 55):
 * the traffic channel's positions 13 and 65 of 104, and once the first burst of the packet
 * channel's 52-multiframe was read. */
uint8_t l1_afc_state(bool *due) {
	if (l1_pdch_busy()) {
		*due = l1.fn % 52u == 1u;
		return L1_AFC_TRACK_PACKET;
	}
	if (l1.dm && l1.dm_tch) {
		unsigned int start = 13u * gsm_l1_tch_phase(l1.dm_chan_nr, l1.dm_tn);

		*due = (l1.fn % 104u + 104u - start) % 52u == 13u;
		return L1_AFC_TRACK_TRAFFIC;
	}
	if (l1.dm)
		return L1_AFC_TRACK_DEDICATED;
	return l1.afc_access ? L1_AFC_TRACK_ACCESS : L1_AFC_TRACK_IDLE;
}

/* Mid-frame (INT1): the camp's step, once the frame's bursts are decoded (l1_camp.c). */
static void on_mid(int irq, void *arg) {
	uint8_t state = L1_AFC_TRACK_IDLE;

	(void)irq;
	(void)arg;
	l1_subrange_camp(l1.mode == L1_MODE_CAMP);
	if (l1.mode == L1_MODE_CAMP) {
		/* An access answered with a packet channel ends there, as DM_EST ends one answered with
		 * a dedicated channel: after the packet channel the camp is idle again (0x0D), not 0x0E. */
		if (l1_pdch_busy())
			l1.afc_access = false;
		bool due = false;
		state = l1_afc_state(&due);
		uint16_t afc = l1_afc_camp_frame(state, l1.cell.band, l1.si3_period, due);

		if (afc) {
			l1hw_afc_set(afc & 0x7FFFu, true);
			l1.afc = afc;
		}
	}
	if (l1.mode == L1_MODE_CAMP && l1.probe.phase <= PROBE_QUEUED) {
		l1_camp_frame_start();
		l1_sched_camp_frame(l1.bank ^= 1u);
	}
	if (l1.mode == L1_MODE_CAMP)
		l1_timing_camp_frame(state, l1.si3_period);
	if (l1.mode == L1_MODE_CAMP)
		l1_rest_clock();
	if (l1.ind.head != l1.ind_tail_seen && l1.wake)
		siegsm_sem_post(l1.wake);
	l1.ind_tail_seen = l1.ind.tail;
}

/* Without a job the receiver and the DSP are off, as after the stock's scan (A0BB1D7C, A098449C), and
 * the platform sleeps (gsm_l1_sleep_frames()). The next request waits for the RF init, also on a phone
 * whose supply stays on. */
#define IDLE_RF_FRAMES 8u

static void idle_frame(unsigned int bank) {
	if (l1.drx_wake && --l1.drx_wake == 0) {
		l1_publish_rf_init(bank, false);
		return;
	}
	l1_publish_idle(bank);
	if (l1.idle_rest) {
		if (l1.req.head != l1.req.tail) {
			l1_rf_power(true);
			l1.idle_rest = false;
			l1.drx_dsp = 0;
			l1.drx_wake = 2;
		} else {
			l1_rest_dsp();
		}
	} else if (!l1.drx_wake && ++l1.idle_frames > IDLE_RF_FRAMES) {
		l1_rf_power(false);
		l1.idle_frames = 0;
		l1.idle_rest = true;
		l1.drx_dsp = 1;
	}
}

/*
 * The frame interrupt (tick 0): the frame count, the requests, and the step of every mode but
 * the camp's, whose windows and receives run at the mid-frame interrupt (so that its DSP
 * commands follow the decode of the frame's last burst) and whose uplink blocks start here.
 * Each step publishes the next frame's window in the other bank.
 */
void l1_sched_frame(void) {
	struct gsm_l1_msg m;
	struct gsm_l1_msg conf;
	unsigned int bank = l1.bank;
	unsigned int ind_tail = l1.ind_tail_seen;

	l1.frames++;
	l1.clock += l1.frame_len;
	l1.frame_len = L1HW_TPU_FRAME_TICKS;
	if (l1.mode != L1_MODE_CAMP)
		l1.bank = bank ^= 1u;

	/* Requests wait while a reset is pending and the start-up sequence runs after it: the
	 * FBSB_REQ that follows a RESET_REQ stays queued until the layer is idle again (applied
	 * before the restart, it was lost with the restart, traced). */
	/* A power scan owns its result buffer through the final indication.
	 * Draining the next PM_REQ here used to discard a range before its
	 * first measurement, leaving the bridge waiting forever for F_LAST. */
	/* Hold requests across a shifted CBCH receive until TN0 is restored. */
	while (l1.probe.phase <= PROBE_QUEUED && !l1.cbch_shift && !l1_rf_waking() &&
	       l1.mode != L1_MODE_OFF && l1.mode != L1_MODE_SCAN &&
	       !l1.reset_wait && !l1_handover_waits() && !l1_neighbour_waits() && l1_ring_get(&l1.req, &m))
		l1_sched_apply(&m);
	if (l1.have_fn)
		l1.fn++;
	l1_pdch_frame_any();

	switch (l1.mode) {
		case L1_MODE_OFF:
			/* The start-up sequence (gsm-l1.md fact 12): power-up, RF init, two quiet
			 * frames, RF init again; then the idle windows. */
			switch (boot_frames++) {
				case 0:
					l1hw_tpu_publish(bank, (const struct l1hw_tpu_event[]){{L1HW_TPU_ADVANCE, 31, 0, 0}}, 1, 0x8000C000u);
					break;
				case 1:
					l1_publish_rf_init(bank, true);
					break;
				case 2:
				case 3:
					l1_publish_quiet(bank);
					break;
				case 4:
					l1_publish_rf_init(bank, false);
					break;
				default:
					l1.mode = L1_MODE_IDLE;
					l1_publish_idle(bank);
					break;
			}
			break;
		case L1_MODE_IDLE:
			idle_frame(bank);
			break;
		case L1_MODE_SCAN:
			if (!l1_sched_scan_frame(bank)) {
				l1_flush_scan();
				l1.mode = L1_MODE_IDLE;
				l1_publish_idle(bank);
			}
			break;
		case L1_MODE_FBSB:
			l1_sched_fbsb_frame(bank);
			break;
		case L1_MODE_CAMP:
			if (l1.probe.phase != PROBE_OFF && l1_probe_frame())
				break;
			if (l1.cbch_shift && l1.fn == l1.rx_fn + 3u) {
				/* EL71 A0A6F39E. End the fourth burst's frame on TN0. */
				l1_frame_shift(L1HW_TPU_FRAME_TICKS - l1.cbch_shift);
				l1hw_tpu_mid_irq_tick(9000u - l1.cbch_shift);
				l1.cbch_shift = 0;
			} else {
				/* SGOLD2: start after the last monitor (0x20ce), leaving
				 * 1424 ticks to prepare a combined RX/TX window at 104 MHz.
				 * The neighbour's two shifted frames set their own INT1 below. */
				bool traffic = (l1.dm && l1.dm_tch && l1.tch_phase == 2u) ||
				               l1.pdch_tn != GSM_L1_PDCH_NONE;
				l1hw_tpu_mid_irq_tick(traffic ? L1_CHANNEL_MID_TICKS : L1_MID_FRAME_TICKS);
			}
			if (l1.grant_wait)
				l1.grant_wait--;
			l1_collect_monitor();
			if (!l1.dsp_off)
				l1_dsp_frame_ack();
			l1_tx_frame_ramp(); /* the frame's transmit, published the frame before */
			if (l1.dm)
				l1_select_dedicated(&l1, l1.fn + 1u);
			if (l1.have_fn)
				l1_tx_frame(l1.fn);
			l1_tch_frame_start(); /* TCH_26 must precede a pending SABM. */
			l1_camp_frame_tx();
			l1_pdch_frame_start();
			l1_neighbour_frame();
			break;
	}
	l1_handover_frame();
	/* A pending reset ends the channel right after a block is read (the mid-frame step's, the
	 * step before this interrupt), with BB_OFF, taken at the next frame task; without a block
	 * for thirty frames the channel ends anyway. The confirmation follows the BB_OFF. */
	if (l1.reset_wait == 1u && l1.mode != L1_MODE_OFF) {
		if (l1.block_read || ++l1.reset_frames >= 30u) {
			bool mid = l1.mode == L1_MODE_CAMP && l1.probe.phase <= PROBE_QUEUED;

			l1_to_idle();
			/* This frame's mid-frame step publishes nothing any more, and the TPU would run the
			 * last window, perhaps a transmit one, once more (EL71 A0BAF178, A0A6FC6A). */
			if (mid)
				l1_publish_idle(l1.bank ^= 1u);
			(void)l1_dsp_send(L1_CMD_BB_OFF, NULL, 0);
			l1.reset_wait = l1_dsp_pending() ? 2u : 0u;
		}
	}
	if (l1.reset_wait == 2u && !l1_dsp_pending())
		l1.reset_wait = 0u;
	if (l1.reset_wait == 0u && l1.reset_conf) {
		l1.reset_conf = false;
		memset(&conf, 0, sizeof(conf));
		conf.type = GSM_L1_RESET_CONF;
		(void)l1_ring_put(&l1.ind, &conf);
	}

	if (l1.mode != L1_MODE_CAMP) /* else the mid-frame step, which plans the next window */
		l1_rest_clock();
	if (l1.ind.head != ind_tail && l1.wake)
		siegsm_sem_post(l1.wake);
	l1.ind_tail_seen = l1.ind.tail;
}

int l1_sched_start(void) {
	int ret;

	boot_frames = 0;
	l1.mode = L1_MODE_OFF;
	l1.rf_init_sent = false;
	l1.rf_off = l1.idle_rest = false;
	l1.drx_wake = l1.drx_dsp = 0;
	l1.dsp_rests = l1.dsp_off = false;
	l1_agc_load();
	l1_sched_scan_reset();
	l1_neighbour_reset();
	l1_tx_load();
	ret = l1hw_rf_board_init();
	if (ret < 0)
		return ret;
	l1_subrange_start();
	l1_afc_radio_start();
	l1_afc_update();
	l1hw_afc_init();
	afc_start();
	l1hw_tpu_init(L1HW_TPU_FRAME_TICKS);
	l1_pdch_reset();
	ret = l1hw_tpu_irq_attach(on_frame, NULL, 8);
	if (ret == 0)
		ret = l1hw_tpu_mid_irq_attach(on_mid, NULL, 8);
	if (ret < 0) {
		l1hw_rf_board_stop();
		return ret;
	}
	l1.bank = 0;
	l1hw_tpu_mid_irq_tick(L1_MID_FRAME_TICKS);
	l1hw_tpu_irq_enable(true);
	l1hw_tpu_mid_irq_enable(true);
	l1hw_tpu_start();
	l1hw_sleep_client(gsm_l1_sleep_frames, gsm_l1_slept);
	return 0;
}

void l1_sched_stop(void) {
	l1hw_sleep_client(NULL, NULL);
	/* First, so that no window is published any more; the port closes the last one before it stops. */
	l1hw_tpu_irq_enable(false);
	l1hw_tpu_mid_irq_enable(false);
	l1hw_tpu_stop();
	l1hw_rf_board_stop();
	l1.mode = L1_MODE_OFF;
	l1.dsp_rests = l1.dsp_off = false;
	(void)l1hw_dsp_rest(false);
	cpu_held = L1HW_CPU_LOW;
	l1hw_cpu_request(L1HW_CPU_L1, L1HW_CPU_LOW);
	cpu_lifted = L1HW_CPU_LOW;
	l1hw_cpu_request(L1HW_CPU_RADIO, L1HW_CPU_LOW);
}
