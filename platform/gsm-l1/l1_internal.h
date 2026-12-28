/* SPDX-License-Identifier: MIT */
/*
 * GSM layer 1 internals (doc/hw/gsm-l1*.md): the state shared between the frame interrupt (the
 * scheduler: l1_sched_frame(), l1_sched_*.c) and the thread side (platform/gsm_l1.h), the TPU
 * windows and the DSP's pipe-0 protocol.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include <siegsm/port/os.h>

#include <siegsm/gsm_l1.h>

#include "l1_fcch.h"
#include "l1_ptcch.h"

#define L1_FBSB_TRIES   16u /* FCCH searches one FBSB may take: more don't fit in L1_FCCH_TICKS */

/* The least a search gets, whatever the request says: its own rules end it sooner. */
#define L1_FBSB_FRAMES  300u

/* Neighbour measurements: three monitors a frame, one complete L1CTL list. */
#define L1_NB_MAX       GSM_L1_NEIGH_LIST
#define L1_NB_PER_FRAME 3u
#define L1_SCAN_PER_FRAME 4u

/* ---- DSP pipe 0 (gsm-l1-dsp.md) ---- */

#define L1_CMD_FC_INIT    1u
#define L1_CMD_MODU_INIT  2u
#define L1_CMD_IQ_SWAP_1  3u
#define L1_CMD_IQ_SWAP_2  4u
#define L1_CMD_DEC_INIT   5u
#define L1_CMD_CIPH_KEY   6u
#define L1_CMD_CCH_RX     7u
#define L1_CMD_CCH_TX     8u
#define L1_CMD_TCH_26     9u
#define L1_CMD_PDCH       11u
#define L1_CMD_BB_OFF     13u
#define L1_CMD_IDLE       14u
#define L1_CMD_DTX_ON     30u
#define L1_CMD_RF_ADAPT   67u

/* Shared words (gsm-l1-dsp.md fact 9). */
#define L1_W_FCCH_RESULT  89u /* status, start, quality, rms, frequency */
#define L1_W_SCH_POSITION 103u
#define L1_W_BLOCK_FREQ   0x90u /* channel 0's frequency estimate, taken with (v & 0x3FFF) + 0x4000 */
#define L1_W_SCH_RESULT   112u /* metric, status, data low, data high */
#define L1_W_FRAME_STATUS 0xC0u /* the DSP's per-frame result, the monitor's first slot, taken with bit 15 */
#define L1_W_MON_INDEX    191u
#define L1_W_MON_VALUES   192u
#define L1_W_RX_REFERENCE    0x57Au
#define L1_W_RACH         0xC8u /* type, sync, reserved, ra, bsic */
#define L1_W_UL_BLOCK     0xCDu /* 23 bytes, little-endian, in 12 words */
#define L1_W_DL_STATUS    0xDAu
#define L1_W_DL_BLOCK     0xDBu /* 23 bytes, little-endian, in 12 words */
#define L1_W_TCH_UL_FACCH  0x11Du /* the uplink FACCH block, 23 bytes in 12 words; written for the DSP
                                  * by L1_W_TCH_UL_GO */
#define L1_W_TCH_UL_GO    0x11Cu /* 1: send the block in L1_W_TCH_UL_FACCH */
#define L1_W_TCH_UL_SACCH  0x129u /* the uplink SACCH block: its two header bytes, then 21, in 12 words */
#define L1_W_TCH_FACCH_PRESENT 0x141u
#define L1_W_TCH_DL_FACCH      0x143u
#define L1_W_TCH_DL_SACCH      0x151u
#define L1_W_SPEECH_ERRORS     0x188u

/* The DSP's block status word after a receive: bits 15:4 are the UNK5 class of the block, the
 * low nibble 0 says a new block is in L1_W_UL_BLOCK.., 3 that the ARM took it and 6 that the
 * fourth burst is still being decoded (stock traces, 2026-12-07). */
#define L1_DL_NEW      0x0u
#define L1_DL_FAILED   0x2u
#define L1_DL_TAKEN    0x3u
#define L1_DL_BUSY     0x6u
#define L1_DL_EARLY1   0x4u /* decoded from the block's first burst (gsm-l1-dsp.md fact 61) */
#define L1_DL_SUSPECT  0x8u /* decoded from its first two bursts (fact 61); bit 1 is the CRC */

/*
 * A thread-context command: blocks until the DSP took it (and returns 0) or -EIO when it refused
 * it. dsp_l1_send() from the frame interrupt returns at once (-EBUSY while the DSP has not taken
 * the previous one); dsp_l1_reply() then tells the outcome.
 */
int l1_dsp_cmd(uint16_t id, const uint16_t *params, size_t n);
int l1_dsp_send(uint16_t id, const uint16_t *params, size_t n);
bool l1_dsp_pending(void);
int l1_dsp_reply(void);

/*
 * The GSM set-up the stock sends after BRANCH (gsm-l1-dsp.md fact 3), less the speech decoder
 * profiles: holds the DSP awake (until l1_dsp_release()), loads the audio personality's GSM
 * values and leaves the receiver off. 0, or the negative errno of the first refused command.
 */
int l1_dsp_setup(void);
void l1_dsp_release(void);
/*
 * After BB_OFF the modulator needs MODU_INIT again before it transmits (the stock: 8.0444 s):
 * queued by l1_dsp_rearm_modulator(band) for the frame interrupt, sent by l1_dsp_setup_poll()
 * once the pipe is free; true once nothing is pending. The MODU_INIT carries the band's I/Q
 * offsets (EELITE 65, l1_modu_cal.h), as the stock's does after a change of band (A0BADF62).
 */
void l1_dsp_rearm_modulator(unsigned int band);
/* The band sent on from now: another MODU_INIT when it isn't the last one's (A09847F6). */
void l1_dsp_modulator_band(unsigned int band);
bool l1_dsp_setup_poll(void);
/* BB_OFF and IDLE, as the stock ends a session. */
void l1_dsp_sleep(void);

/* The AFC state word the FCCH job uses. */
void l1_dsp_rx_reference(uint16_t state);

/* ---- results the scheduler reads in the frame interrupt ---- */

void l1_dsp_fcch_arm(void);
/* Once the status word changed: out[5] is the job's result. */
bool l1_dsp_fcch_done(uint16_t out[5]);
/* The position in bits of the FCCH found by a window that is over; false without one. */
bool l1_dsp_fcch_position(uint16_t *start);
bool l1_dsp_sch_busy(void);
void l1_dsp_sch_arm(void);
bool l1_dsp_sch_done(uint16_t out[4], int16_t *position);
/* The monitor results: the DSP writes them from word L1_W_MON_VALUES + index, one per MONON of
 * the window. */
void l1_dsp_mon_index(unsigned int index);
unsigned int l1_dsp_mon_next(void); /* where the next one goes */
void l1_dsp_frame_ack(void);
/* The monitor's result at word L1_W_MON_VALUES + m: the level in quarter dB, or < 0 when none;
 * the slot is reset for the next window. */
int16_t l1_dsp_mon_level(unsigned int m);
int16_t l1_dsp_camp_level(unsigned int region);

/* Access burst: eight-bit RA, selector zero, serving BSIC (gsm-l1-dsp.md fact 17). */
void l1_dsp_rach_words(uint8_t ra, uint8_t bsic);
/* The PTCCH's access burst with its ones, 8 or 11 bits of them, in the same record. */
void l1_dsp_ptcch_burst(uint8_t bsic, bool wide);
/* The PTCCH's block, which the packet mode decodes by itself: its octet for a timing advance index;
 * false when it is bad or none came since l1_dsp_ptcch_clear(). */
void l1_dsp_ptcch_clear(void);
bool l1_dsp_ptcch_octet(unsigned int index, uint8_t *octet);
/* The next uplink block, in little-endian words. */
void l1_dsp_ul_block(const uint8_t block[GSM_L1_BLOCK_BYTES]);
/* The downlink block when a new one arrived; marks it taken. */
/* The DSP decoded the block from its first 1 or 2 bursts (gsm-l1-dsp.md fact 61). */
bool l1_dsp_dl_early(unsigned int bursts);
bool l1_dsp_dl_block(uint8_t block[GSM_L1_BLOCK_BYTES], unsigned int *status,
                     uint8_t *errors);

/* ---- CCH_RX / CCH_TX parameter sets (gsm-l1-dsp.md fact 9) ---- */

/* UNK3, UNK4, UNK5, UNK6 as the stock sends them for each block class. */
enum l1_blk_class {
	L1_BLK_DED = 0,   /* SDCCH, FACCH: 0, 0, 0, 0 */
	L1_BLK_BCCH = 1,  /* 7, 0, 1, 1 */
	L1_BLK_PCH = 2,   /* 7, 0, 2, 3 */
	L1_BLK_SACCH = 3, /* 7, 0, 3, 0 */
	L1_BLK_CBCH = 4,  /* 7, 0, 4, 4, combined TN0 */
};

int l1_dsp_cch_rx(unsigned int tsc, enum l1_blk_class cls, uint32_t fn);
int l1_dsp_cch_tx(unsigned int tsc, uint32_t fn);
/* Both are non-blocking: 0, or -EBUSY (the DSP still busy with the previous command). */
/* TCH_26 (gsm-l1-dsp.md fact 34): the stock's full-rate speech channel. Non-blocking. */
int l1_dsp_tch26(unsigned int tn, unsigned int tsc, uint32_t fn, uint8_t type, uint8_t sub);
/* The uplink block of the traffic channel, written from its last word as the stock does. */
void l1_dsp_tch_ul(const uint8_t block[GSM_L1_BLOCK_BYTES], unsigned int base);
void l1_dsp_tch_facch_go(void);
/* 1 for a block, 0 if absent, -EBADMSG for failed FACCH (gsm-l1-dsp.md fact 52). */
int l1_dsp_tch_dl(uint8_t block[GSM_L1_BLOCK_BYTES], bool facch, uint16_t *errors);

/* ---- the packet channel's mode (gsm-l1-dsp.md facts 38-43) ---- */

/* PDCH for one timeslot, its blocks from fn on; usf the uplink TBF's (L1_PDCH_NO_USF: none).
 * Non-blocking: 0 or -EBUSY. */
#define L1_PDCH_NO_USF 8u
int l1_dsp_pdch(unsigned int tsc, unsigned int usf, uint32_t fn);
/* The uplink of the next block: a block (CS-1 through CS-4 data or CS-1 control) or none
 * (block NULL), written two frames before the block's first. */
bool l1_dsp_pdch_ul_selected(void);
void l1_dsp_pdch_ul(const uint8_t *block, uint8_t len, bool control);
/* The downlink block the DSP decoded last, once: true when there was a new one; *good: its CRC
 * held; *data: a block of the channel's (not the DSP's own filler); *errors: of its 456 bits. */
bool l1_dsp_pdch_dl(uint8_t block[GSM_L1_PDCH_MAX], uint8_t *len, bool *good, bool *data,
                    uint16_t *errors);

/* ---- the TPU windows (l1_windows.c) ---- */

/* Telegram slots of a bank (20): the receivers, the monitors, the transmitter. */
#define L1_SLOT_RX_CHANNEL  0u /* BCCH/CCCH/SDCCH receive: R1, three bytes */
#define L1_SLOT_RX_GAIN     1u /* and R2, two bytes; FCCH and SCH use them too */
#define L1_SLOT_MON_CHANNEL 3u /* the serving cell's monitor, R1 and R2 */
#define L1_SLOT_MON_GAIN    4u
#define L1_SLOT_TX_CHANNEL  5u /* the uplink burst: R1 and R3 */
#define L1_SLOT_TX_POWER    6u /* then R3, one or three bytes */
#define L1_SLOT_NB_CHANNEL  7u /* monitors k = 0..2: R1 at 7 + k */
#define L1_SLOT_NB_GAIN     10u /* and R2 at 10 + k */
/* The scan's fourth monitor takes the receive's slots, which no scan window uses. */
#define L1_SLOT_SCAN_CHANNEL(k) ((k) < L1_NB_PER_FRAME ? L1_SLOT_NB_CHANNEL + (k) : L1_SLOT_RX_CHANNEL)
#define L1_SLOT_SCAN_GAIN(k)    ((k) < L1_NB_PER_FRAME ? L1_SLOT_NB_GAIN + (k) : L1_SLOT_RX_GAIN)
#define L1_SLOT_TX_R6       13u /* the Bright's R6 = 0 before the transmit's R4 */
#define L1_SLOT_TX_R4       14u /* R4 = 0 ends a receive and a transmit */
#define L1_SLOT_RX_END      14u
/* The RF init telegrams: slots 0-6, 0-7 on the S68 (gsm-l1-rf.md fact 8), 0-18 on the Bright
 * (gsm-l1-rf-bright6pla.md fact 8). */
#define L1_SLOT_RF_INIT     0u

/* Event groups: the stock's numbering (gsm-l1.md fact 13). */
#define L1_G_FRAME 0u
#define L1_G_TX    1u  /* the uplink burst */
#define L1_G_GSM   2u  /* the band's events: T_OUT8, the band pin */
#define L1_G_DCS   3u
#define L1_G_MON   6u  /* the serving cell's monitor */
#define L1_G_RX    10u
#define L1_G_NB    11u /* the neighbour monitors */
#define L1_G_ADC   15u
#define L1_G_PA    20u /* the power telegram and the PA control strobe */
#define L1_G_CLOSE 31u

struct l1_win {
	struct l1hw_tpu_event ev[L1HW_TPU_MAX_EVENTS];
	unsigned int n;
	uint32_t groups;
};

/* Appends an event; the groups accumulate. */
void l1_win_add(struct l1_win *w, uint16_t op, unsigned int group, uint16_t tick, uint32_t tr);
#define L1_WIN_SET(w, g, t, tr) l1_win_add((w), L1HW_TPU_SET, (g), (t), (tr))
#define L1_WIN_CLR(w, g, t, tr) l1_win_add((w), L1HW_TPU_CLEAR, (g), (t), (tr))

/*
 * A window is composed in one static buffer (interrupt context only) and published for the next
 * frame with the groups it names: l1_win_begin(), the parts, l1_publish().
 */
struct l1_win *l1_win_begin(void);
void l1_publish(unsigned int bank, const struct l1_win *w);
void l1_win_frame(struct l1_win *w);
void l1_win_close(struct l1_win *w);
/* A normal burst: the receiver on from 0x01BE, the equaliser strobe at 0x0256, off at 0x075C. */
void l1_win_rx(struct l1_win *w);
/* The serving cell's monitor at 0x1C52 (MONON at 0x1EBE). */
void l1_win_monitor(struct l1_win *w);
/* Four monitors one timeslot apart from the frame's first on, all of l1_slots_monitor_at()'s carrier
 * and gain: in place of the receive and the monitor. */
void l1_win_interference(struct l1_win *w);
/* Neighbour monitor k of the frame at the stock's bases 0x0A10, 0x1000, 0x15F0 (the second and
 * third overlap an uplink burst: no neighbours in a frame that transmits). */
void l1_win_neighbour(struct l1_win *w, unsigned int k);
/* An uplink burst (access or normal), moved by the timing advance. */
/* The transmit window's band group: the stock's group 3 is DCS 1800's and PCS 1900's, group 2 both
 * low bands' (gsm-l1.md fact 31). */
static inline bool l1_high_band(uint8_t band) {
	return band == GSM_L1_BAND_DCS1800 || band == GSM_L1_BAND_PCS1900;
}
void l1_win_tx(struct l1_win *w, bool high_band, unsigned int timing_advance, bool normal);

/* The sync windows, published with the stock's group enables. */
enum l1_fcch_step {
	L1_FCCH_START = 0, /* FCCH detection runs in the next frame */
	L1_FCCH_PREP = 1,  /* receiver settling */
	L1_FCCH_HOLD = 2,  /* the command is still with the DSP */
};
void l1_publish_idle(unsigned int bank);
void l1_publish_fcch(unsigned int bank, enum l1_fcch_step step);
void l1_publish_sch(unsigned int bank);
/* A search in a traffic channel's lengthened idle frame; at: the SCH's tick in it. */
void l1_publish_neighbour_fcch(unsigned int bank);
void l1_publish_neighbour_sch(unsigned int bank, uint16_t at);
void l1_publish_rf_init(unsigned int bank, bool first);
void l1_publish_quiet(unsigned int bank);
/* The scan's window: four monitors, the first three the camp's neighbour monitors. */
void l1_publish_scan(unsigned int bank);

/* Telegram slots of a bank. */
/* The receive window at gain state. */
void l1_slots_receive(unsigned int bank, struct gsm_l1_channel c, uint16_t state);
uint16_t l1_slots_receive_sync(unsigned int bank, struct gsm_l1_channel c);
uint16_t l1_slots_monitor(unsigned int bank, struct gsm_l1_channel c);
void l1_slots_monitor_at(unsigned int bank, struct gsm_l1_channel c, uint16_t state);
/* The sync, scan and camp slots return the gain state they were written with (l1_agc_gain()), for
 * the reading that comes of them. */
uint16_t l1_slots_neighbour(unsigned int bank, unsigned int k, struct gsm_l1_channel c);
void l1_slots_transmit(unsigned int bank, struct gsm_l1_channel c);
void l1_slots_rf_init(unsigned int bank);

/* The stock's group enables of the sync windows (gsm-l1.md facts 15-16). */
#define L1_SCH_BOUNDARY   0x0E8Bu /* the CORRECTION after the SCH window: the SCH frame ends there */
/* SCH frame correction, gsm-l1-dsp.md fact 54. Avoid unsigned rollover on bad DSP data. */
static inline uint32_t l1_after_sch_ticks(int16_t position) {
	int32_t correction = 0x1ADB + position - 0x256;
	if (correction < -9999 || correction > 9999)
		return 16266u;
	if (correction < 0)
		correction += (int32_t)L1HW_TPU_FRAME_TICKS;
	return L1HW_TPU_FRAME_TICKS + (uint32_t)correction;
}

#define L1_FRAME_ADVANCE  48u      /* the frame boundary before the FCCH burst: the stock's CORRECTION (T-EL71-IDLE: 0x10E7 for start 11797) */
#define L1_MID_FRAME_TICKS 0x2300u /* INT1: the camp's step, after the monitor windows (0x20D0) */

/* ---- queues between the thread side and the scheduler ---- */

/* A single-producer, single-consumer ring of messages. */
struct l1_ring {
	struct gsm_l1_msg *slot;
	unsigned int size;
	volatile unsigned int head; /* written by the producer */
	volatile unsigned int tail; /* written by the consumer */
};

bool l1_ring_put(struct l1_ring *r, const struct gsm_l1_msg *m);
bool l1_ring_get(struct l1_ring *r, struct gsm_l1_msg *m);

/* ---- the scheduler's state (l1_sched.c) ---- */

enum l1_mode {
	L1_MODE_OFF,   /* TPU stopped */
	L1_MODE_IDLE,  /* frames run, nothing received */
	L1_MODE_SCAN,  /* the power scan */
	L1_MODE_FBSB,  /* FCCH and SCH on l1.cell */
	L1_MODE_CAMP,  /* on l1.cell: BCCH, CCCH, dedicated channels */
};

/* The page mode of the own paging block's messages (TS 44.018 10.5.2.26); "same as before"
   leaves it as it is. */
enum l1_page_mode {
	L1_PAGE_NORMAL,
	L1_PAGE_EXTENDED, /* the block two paging blocks on is read too */
	L1_PAGE_REORG,    /* every CCCH block: no DRX */
};

enum l1_tx_kind {
	L1_TX_NONE = 0,
	L1_TX_RACH,
	L1_TX_BLOCK, /* the first or a later burst of an uplink block */
	L1_TX_ACCESS, /* a handover's access burst on the dedicated channel */
};

enum l1_fbsb_phase {
	L1_FBSB_RF_QUIET,
	L1_FBSB_RF_INIT,
	L1_FBSB_FC_PREP,
	L1_FBSB_FC_WAIT_CMD,
	L1_FBSB_FC_WAIT,
	L1_FBSB_SCH_RX,
	L1_FBSB_SCH_READ,
};

/* An uplink block: pending from the thread side, active from its first burst to the frame
 * after its fourth. */
#define L1_PDCH_TX_SLOTS 6u /* the packet channel's uplink blocks: those going out and waiting */

struct l1_tx_slot {
	volatile bool pending;
	bool queued;
	uint8_t next[GSM_L1_BLOCK_BYTES];
	bool written; /* the words are in the shared RAM, the command is not sent yet */
	bool active;
	bool used;        /* layer 2 has sent a block on this channel */
	bool fill;        /* the pending block is layer 1's own */
	bool unconfirmed; /* the active one is: layer 2 waits for no confirmation */
	uint32_t last_fn;
	uint8_t block[GSM_L1_BLOCK_BYTES];
};

/* TS 45.002 section 6.2.3. The caller passes the air frame of this burst. */
static inline struct gsm_l1_channel l1_assigned_carrier(const struct gsm_l1_assignment *a,
                                                        struct gsm_l1_channel serving, uint32_t fn) {
	static const uint8_t rn[114] = {
	        48, 98, 63, 1, 36, 95, 78, 102, 94, 73, 0, 64,
	        25, 81, 76, 59, 124, 23, 104, 100, 101, 47, 118, 85,
	        18, 56, 96, 86, 54, 2, 80, 34, 127, 13, 6, 89,
	        57, 103, 12, 74, 55, 111, 75, 38, 109, 71, 112, 29,
	        11, 88, 87, 19, 3, 68, 110, 26, 33, 31, 8, 45,
	        82, 58, 40, 107, 32, 5, 106, 92, 62, 67, 77, 108,
	        122, 37, 60, 66, 121, 42, 51, 126, 117, 114, 4, 90,
	        43, 52, 53, 113, 120, 72, 16, 49, 7, 79, 119, 61,
	        22, 84, 9, 97, 91, 15, 21, 24, 46, 39, 93, 105,
	        65, 70, 125, 99, 17, 123,
	};
	if (!a->count)
		return a->fixed ? a->carrier : serving;

	unsigned int n = a->count;
	fn %= GSM_L1_HYPERFRAME;
	unsigned int index = fn;
	if (a->hsn) {
		unsigned int mask = 1;
		while (mask < n)
			mask = 2 * mask + 1;
		unsigned int t3 = fn % 51;
		unsigned int r = (a->hsn ^ ((fn / 1326) & 63u)) + t3;
		index = (fn % 26 + rn[r]) & mask;
		if (index >= n)
			index += t3 & mask;
	}
	return (struct gsm_l1_channel){a->carrier.band, a->ma[(index + a->maio) % n]};
}

/* Same elapsed-time convention as layer 23's immediate assignment. */
static inline bool l1_frequency_due(uint32_t fn, uint16_t start) {
	unsigned int ahead = (start + 42432u - fn % 42432u) % 42432u;
	return ahead == 0 || ahead >= 32024u;
}

struct l1_sched_state {
	volatile enum l1_mode mode;
	volatile uint32_t frames; /* interrupts so far */
	volatile uint32_t fn;     /* the frame that just started, once have_fn */
	volatile bool have_fn;
	/* Ticks to the start of the frame that runs, modulo 2^32, and its length: the handover's clock
	 * across two cells. Not kept over an SCCU sleep, which no dedicated channel has. */
	uint32_t clock, frame_len;
	volatile uint8_t reset_wait; /* RESET_REQ pending: 1 until a block is read, 2 until its BB_OFF is taken */
	uint8_t reset_frames;    /* the frames the reset waited for a block (thirty at most) */
	bool reset_conf;         /* its confirmation follows the BB_OFF */
	volatile bool block_read; /* a downlink block was read at the mid-frame step (the reset stops the DSP after it) */
	unsigned int bank;
	struct gsm_l1_channel cell;
	struct gsm_l1_channel tch_rx, sacch_rx;
	struct gsm_l1_channel dm_carrier, pdch_carrier, rx_carrier;
	struct gsm_l1_assignment dedicated, packet, pending_freq;
	bool freq_pending;
	uint16_t freq_fn;
	uint8_t freq_tsc;
	siegsm_sem_t *wake; /* posted when an indication arrives (the thread side's) */

	/* the power scan */
	unsigned int scan_at;    /* next channel index into the scan table */
	unsigned int scan_from, scan_to; /* index range, to exclusive */
	uint8_t scan_bands;      /* 1 << enum l1hw_rf_band, or 0: all bands */
	unsigned int scan_tail;  /* windows after the last channel: two, so the last results arrive */
	struct gsm_l1_msg scan_ind; /* the PM_IND being filled */

	/*
	 * What the monitors measured. A window published at an interrupt runs in the next frame,
	 * and the DSP writes its results at the next window's first MONON, into the result region
	 * that window's MON_INDEX names (words 192 + 4 * parity, up to four monitors). So the results
	 * of the window published at interrupt F are in the region of interrupt F + 1 when F + 3
	 * runs: each interrupt reads the record of three interrupts ago (hist[frames % 3]) from the
	 * region it is about to publish into. A monitor window with no monitor window after it is
	 * never reported.
	 */
	struct l1_mon_hist {
		bool serving;    /* the serving cell's monitor ran (word 192) */
		bool neighbours; /* or the neighbours of nb_slots (words 192..) */
		uint8_t nb_slots[L1_NB_PER_FRAME];
		uint16_t scan_req[L1_SCAN_PER_FRAME]; /* the scan's channel indices */
		uint16_t gain[L1_SCAN_PER_FRAME]; /* the gain state each monitor ran at */
	} hist[3];
	unsigned int scan_pass;  /* the scan's passes over its channels */
	unsigned int scan_pass_frame; /* the frame (frames) the pass began in */
	bool scan_first;         /* a channel of the range was never scanned: all passes */
	bool scan_measured;      /* the pass had a channel to measure */
	uint16_t rx_gain;        /* the gain state of the camp's receive windows, set at a block's first */
	uint16_t afc;            /* AFCVAL as written, bit 15 the output enable */

	/* EL71 A0983900. Queued separately from the serving camp. */
	struct {
		enum { PROBE_OFF, PROBE_QUEUED, PROBE_ARMED, PROBE_LISTEN, PROBE_CLEAR } phase;
		struct gsm_l1_channel cell;
		uint8_t windows, age;
		uint32_t token, queued_frame;
		int8_t carrier;
	} probe;

	/* FCCH and SCH */
	volatile enum l1_fbsb_phase fbsb;
	unsigned int count;
	unsigned int fc_tries;
	unsigned int fc_frames;
	struct l1_fcch_search fc_search;
	uint32_t fc_clock;       /* ticks of the search so far, to this frame's start */
	uint32_t fc_length;      /* this frame's */
	uint32_t fc_from;        /* fc_clock where the try's window began */
	unsigned int sch_tries;
	unsigned int sch_reads; /* interrupts since the SCH frame was cut */
	bool fc_sent;
	bool rf_init_sent; /* an RF init window went out since the start: later ones send .again */
	uint16_t fcch[5];
	uint16_t fc_tick;
	uint16_t sch[4];
	int16_t sch_position;
	struct gsm_l1_fbsb_trace fbsb_trace[L1_FBSB_TRIES];
	uint8_t fbsb_ccch_mode;
	uint16_t fbsb_timeout_frames;

	/* camped */
	uint8_t ccch_mode;
	bool cbch_enabled;
	uint8_t cbch_tsc, cbch_tn, cbch_skip_pages;
	bool cbch_reserved, cbch_selected;
	uint8_t cbch_period, cbch_combined, si3_period, si3_combined;
	bool pwrc; /* the cell lowers the power of its channels off the BCCH carrier (SI3, SI6) */
	bool dtx_full, dtx_half; /* bursts of a silent call may stay out on a full, a half rate channel */
	bool dtx_on;             /* and the DSP knows */
	uint16_t cbch_protected_mf;
	/* DRX (D86, l1_camp.c): with the paging plan (cbch_period, cbch_combined, paging_block and
	 * paging_extended) only the own paging block is read, and the platform's SCCU sleep runs
	 * between. */
	uint16_t paging_block, paging_extended;
	uint8_t page_mode;    /* enum l1_page_mode, as the own paging block last gave it */
	uint8_t drx_wake;     /* windows still to go before a receive: 2 the empty one, 1 the RF init */
	uint8_t drx_dsp;      /* after a block: 1 BB_OFF still to go, 2 IDLE */
	bool drx_measured;    /* the last wake-up measured the neighbours */
	bool rf_off;          /* the receiver's supply is off: no window until drx_wake has run */
	uint32_t rf_off_at;
	uint8_t idle_frames;
	bool idle_rest;       /* no job: receiver and DSP off until a request, and the sleep may run */
	uint8_t drx_monitors; /* monitor windows still to go after a block */
	uint32_t drx_win_fn;  /* the frame the window published last runs in */
	bool drx_win_empty;   /* and whether it carries nothing */
	uint32_t drx_bcch_fn; /* the start of the BCCH block read last */
	struct gsm_l1_sleep_info drx_info;
	uint16_t cbch_shift, grant_wait;
	uint32_t shift_frame; /* the frame (frames) whose length l1_frame_shift() changed last */
	uint32_t cbch_skip_fn;
	uint8_t bsic;
	uint8_t tsc; /* the serving cell's */
	uint8_t rxlev; /* its level, RXLEV */

	/* the dedicated channel: chan_nr as L1CTL has it (0x20 | s for SDCCH/4, 0x40 | s for
	 * SDCCH/8) */
	volatile bool dm;
	uint8_t dm_chan_nr;
	uint8_t dm_sub;
	bool dm_sdcch8;
	/* the traffic channel (l1_tch.c): full rate on timeslot dm_tn of the serving cell. Its
	 * phase: 1 the TCH_26 command is not sent, 2 the TPU frame runs on the timeslot, 3 released
	 * and the frame moves back at the next frame start. */
	bool dm_tch;
	uint8_t tch_type;
	uint8_t dm_tn;
	uint8_t tch_phase;
	bool tch_sacch_started; /* first full SACCH period since assignment */
	bool tch_restart; /* the command is to go again, the frame staying on the timeslot */
	bool tch_again;   /* a channel asked for while its predecessor is released: it starts after */
	struct {
		uint32_t facch_tx, facch_rx, sacch_tx, sacch_rx, bad; /* bad: a block the DSP flagged */
		uint32_t fn; /* the frame the channel started on */
		uint32_t first_bad, last_bad, periods;
		uint16_t first_errors;
		uint8_t last_quality;
		uint8_t ta;
		uint32_t dtx; /* bursts of silence left out */
	} tch_stat;
	uint8_t dm_ta;
	uint8_t dm_power, ta_order; /* last orders, held until the schedule applies them */
	uint8_t tx_target, tx_level, tx_report; /* target, applied, saved for SACCH */
	uint8_t dm_tsc;
	uint8_t dm_cipher; /* 0: off, else the A5 algorithm number */
	uint8_t dm_key[GSM_L1_KEY_BYTES];
	struct l1_tx_slot tx_dcch;
	struct l1_tx_slot tx_acch;
	uint8_t old_reports; /* SACCH periods since layer 3's last block */
	uint8_t tx_kind; /* enum l1_tx_kind: what the frame after the one being published carries */
	bool dsp_ready; /* the set-up commands queued for the interrupt are through */
	/* the downlink block being received */
	uint8_t rx_chan_nr;
	uint8_t rx_link_id;
	uint32_t rx_fn; /* of the block's first burst */
	unsigned int rx_bursts; /* 0 when none is expected */

	/* the packet data channel (l1_pdch.c): tn GSM_L1_PDCH_NONE when off */
	volatile uint8_t pdch_tn;
	uint8_t pdch_tsc;
	volatile bool pdch_ul;   /* an uplink TBF: RTS_INDs are wanted */
	uint8_t pdch_phase;      /* enum l1_pdch_phase (l1_pdch.c) */
	uint8_t pdch_cmd_frames; /* frame starts since the last command went out (0: none in flight) */
	uint8_t pdch_dsp_usf;    /* the USF the DSP's mode was started with (L1_PDCH_NO_USF: none) */
	uint8_t pdch_new_usf;    /* assigned USF for the next PDCH command (L1_PDCH_NO_USF: none) */
	uint32_t pdch_on_fn;     /* the first block of the mode */
	uint32_t pdch_ul_fn;     /* the block whose uplink record is written (0: none) */
	uint8_t pdch_usf;        /* the USF of the block received last */
	uint32_t pdch_rts_fn;    /* the block of the RTS_IND sent last (0: none) */
	uint8_t pdch_ul_ref;     /* uplink TBF owning pending data */
	uint8_t pdch_candidate; /* pending data index + 1 until the DSP selects it */
	uint8_t pdch_rxlev;      /* its level, RXLEV */
	uint8_t pdch_ta;         /* the packet channel's own timing advance, when pdch_ta_valid */
	bool pdch_ta_valid;
	struct l1_ptcch ptcch;   /* the continuous timing advance */
	uint8_t pdch_power;      /* MS_TXPWR_MAX_CCH's level: its most, and its access's */
	uint8_t pdch_tx_pcl;     /* the level of the block going out */
	uint8_t pdch_release_frames; /* the release asked for: frames since (0: none; thirty end it whatever came) */
	struct {
		struct l1_pdch_slot {
			bool pending, active;
			uint8_t len;
			uint8_t block[GSM_L1_PDCH_MAX];
		} slot;
		uint32_t fn;        /* the block it is for (pending), or goes out in (active) */
		uint32_t req_fn;    /* the frame the upper layers named (confirmed as such) */
	} pdch_tx[L1_PDCH_TX_SLOTS]; /* the uplink blocks: pending for fn, then active until confirmed */
	/* counters for the report (gsm_l1_pdch_trace) */
	struct gsm_l1_pdch_trace pdch_stat;

	/* an access burst to send */
	volatile bool rach_pending;
	bool afc_access; /* an access burst went out, no channel or DM_REL since (the AFC's 0x0E) */
	uint8_t rach_ra;
	uint32_t rach_fn;

	/* a handover (l1_handover.c) */
	struct {
		enum l1_handover_phase {
			L1_HO_OFF,
			L1_HO_LEAVING,   /* the old channel, until the DSP can be stopped */
			L1_HO_SYNC,      /* the search for the new cell, or its failure */
			L1_HO_ON,        /* on the new cell */
			L1_HO_RETURNING, /* the new channel, as LEAVING */
		} phase;
		enum l1_handover_access {
			L1_ACCESS_OFF,
			L1_ACCESS_ON,   /* access bursts and nothing else */
			L1_ACCESS_MUTE, /* nothing at all */
		} access;
		uint8_t frames; /* waited so far, LEAVING and RETURNING */
		struct gsm_l1_channel cell;
		uint8_t bsic, reference;
		bool until_advance;
		uint16_t timeout_frames, bursts;
	} ho;

	/* neighbour cells measured in the free frames */
	uint8_t nb_n;
	struct {
		struct gsm_l1_channel c;
		uint8_t tn;
		uint16_t sum;
		uint8_t count;
	} nb[L1_NB_MAX];
	unsigned int nb_at;
	uint8_t nb_round_left;  /* the idle round's neighbour measurements still to take */
	uint32_t nb_round_from; /* the frame the round started */
	struct l1_due_monitor {
		uint32_t due;
		uint16_t gain;
		uint8_t slot;
		bool valid;
	} monitor[4];

	struct l1_ring req; /* thread -> scheduler */
	struct l1_ring ind; /* scheduler -> thread */
	unsigned int ind_tail_seen; /* by the wake-up */
};

static inline void l1_select_dedicated(struct l1_sched_state *s, uint32_t air) {
	if (s->freq_pending && l1_frequency_due(air, s->freq_fn)) {
		s->dedicated = s->pending_freq;
		if (s->dm_tch && s->tch_phase == 2 && s->dm_tsc != s->freq_tsc)
			s->tch_restart = true;
		s->dm_tsc = s->freq_tsc;
		s->freq_pending = false;
	}
	s->dm_carrier = l1_assigned_carrier(&s->dedicated, s->cell, air);
}

extern struct l1_sched_state l1;

/* The cell options of an SI3 or, on a channel, an SI6 (TS 44.018 10.5.2.3): bits 6 and 5 say may,
 * shall or shall not use DTX; the SI6's bit 8 makes them a table of their own for each rate. */
static inline void l1_cell_options(uint8_t octet, bool sacch) {
	unsigned int dtx = (octet >> 4 & 3u) | (sacch && octet & 0x80u ? 4u : 0u);

	l1.pwrc = (octet & 0x40u) != 0;
	l1.dtx_full = sacch ? dtx != 2u && dtx != 6u : dtx < 2u;
	l1.dtx_half = sacch && dtx >= 3u;
}

/* A SACCH block: its L1 header, a UI frame of SAPI 0, the message. */
static inline void l1_sacch_options(const uint8_t block[GSM_L1_BLOCK_BYTES]) {
	if ((block[2] & 0x1Cu) == 0 && block[3] == 3 && block[5] == 6 && block[6] == 0x1E)
		l1_cell_options(block[14], true);
}

/* EL71 A0BAE12E: with PWRC the BCCH carrier's bursts of a hopping channel are stronger than the
 * channel's others, so that the reported level leaves them out. */
static inline bool l1_level_counts(struct gsm_l1_channel c) {
	return !l1.pwrc || l1.dedicated.count < 2 || c.arfcn != l1.cell.arfcn || c.band != l1.cell.band;
}

void l1_rf_power(bool on);
void l1_rest_dsp(void);

/* No request is taken while the receiver is off or starting: each finds it ready. */
static inline bool l1_rf_waking(void) {
	return (l1.mode == L1_MODE_CAMP || l1.mode == L1_MODE_IDLE) &&
	       (l1.rf_off || l1.drx_wake || l1.idle_rest);
}

static inline void l1_frame_length(uint32_t ticks) {
	l1.frame_len = ticks;
	l1hw_tpu_frame_ticks(ticks);
}

/* Another length for this frame, to move the frame start to or from a timeslot. CORRECTION holds
 * one value a frame, so the timing tracking leaves such a frame alone. */
static inline void l1_frame_shift(uint32_t ticks) {
	l1.shift_frame = l1.frames;
	l1_frame_length(ticks);
}

/* Scheduler start and end (l1_sched.c): the RF board, the AFC and the TPU with its interrupt. */
int l1_sched_start(void);
void l1_sched_stop(void);
/* The frame interrupt: takes the requests, runs the mode's step, publishes the next window. */
void l1_sched_frame(void);
void l1_to_idle(void);
void l1_fbsb_begin(void); /* the search on l1.cell, its limit and the AFC set */

/* l1_sched_sync.c: the power scan's frame step (false when done) and FCCH/SCH's. */
void l1_sched_scan_reset(void); /* at the radio's start: every channel's first scan is to come */
void l1_sched_scan_start(void); /* scan_from, scan_to and scan_bands set */
bool l1_sched_scan_frame(unsigned int bank);
/* GSM322 asks for an idle neighbour after selecting its serving cell.
 * Keep first acquisition and all-CCCH cells on the normal search path.
 * All nine CCCH blocks on non-combined cells leave no 18-frame gap. */
static inline bool l1_probe_allowed(struct gsm_l1_channel target) {
	return l1.mode == L1_MODE_CAMP && l1.have_fn && target.band == l1.cell.band &&
	       target.arfcn != l1.cell.arfcn && l1.ccch_mode == GSM_L1_CCCH_COMBINED &&
	       !l1.reset_wait && !l1.dm && !l1.rach_pending && !l1.grant_wait &&
	       l1.pdch_tn == GSM_L1_PDCH_NONE;
}

static inline void l1_probe_reply(struct gsm_l1_channel cell, uint32_t token, int carrier) {
	struct gsm_l1_msg m = {.type = GSM_L1_FBSB_CONF};
	m.fbsb_conf.cell = cell;
	m.fbsb_conf.fn = l1.fn;
	m.fbsb_conf.probe_token = token;
	m.fbsb_conf.probe_carrier = carrier;
	(void)l1_ring_put(&l1.ind, &m);
}

bool l1_probe_frame(void);
/* An SCH result's BSIC (gsm-l1-dsp.md fact 13). */
static inline uint8_t l1_sch_bsic(const uint16_t sch[4]) {
	return (uint8_t)(sch[2] >> 2 & 0x3Fu);
}

/* l1_neighbour.c: the neighbours' identities, searched for in the idle frame of a traffic or packet
 * channel. */
void l1_neighbour_reset(void);
void l1_neighbour_stop(void);                  /* the channel's frames are others now */
void l1_neighbour_level(unsigned int i, uint8_t rxlev); /* of l1.nb[i], 0xFF: not measured */
void l1_neighbour_frame(void);                 /* the frame start's step */
bool l1_neighbour_waits(void);                 /* the search's frame starts: requests stay queued */
bool l1_neighbour_quiet(uint32_t next);        /* no monitor in next: the frame may be cut short */
bool l1_neighbour_window(unsigned int bank);   /* the search's window published for the next frame */
bool l1_neighbour_idle(void);                  /* the search's window runs in this frame */
void l1_sched_fbsb_frame(unsigned int bank);
void l1_flush_scan(void); /* the PM_IND being filled, as the last */

/* l1_tch.c: the traffic channel. l1_tch_frame_start() at the frame start, l1_tch_frame_step()
 * at the mid-frame interrupt (the downlink blocks, the uplink ones, the next frame's window);
 * true once the step published the window. l1_tch_off() leaves it at once. */
void l1_tch_measure(uint32_t fn, int facch, uint16_t speech, int sacch);
bool l1_tch_burst(uint32_t fn, uint8_t nr);
unsigned int l1_sacch_age(uint32_t fn, unsigned int tn);
void l1_tch_frame_start(void);
bool l1_tch_frame_step(unsigned int bank);
void l1_tch_release(void); /* DM_REL_REQ */
void l1_tch_off(void);    /* the camp ends */
void l1_tch_cut(void);    /* the same, with the frame left on the channel's timeslot */
/* Bursts of a silent call were left out since the last report (DTX-USED). */
bool l1_tch_dtx_used(void);
void l1_tch_xram_release(void); /* layer 1 stops */
void l1_pdch_staging_release(void); /* layer 1 stops */

/*
 * l1_handover.c: a handover. l1_handover_apply() takes the steps, l1_handover_frame() at the end of
 * every frame interrupt leaves a cell where the DSP can be stopped; the search tells its end
 * with l1_handover_found() or l1_handover_failed(). l1_handover_access(): an access burst goes out in the
 * next frame, one of the channel's own. l1_handover_end(): whatever runs is forgotten.
 */
void l1_handover_apply(const struct gsm_l1_msg *m);
void l1_handover_frame(void);
void l1_handover_found(void);
void l1_handover_failed(void);
bool l1_handover_access(void);
void l1_handover_end(void);
/* Requests wait: they are for the cell being gone to. */
static inline bool l1_handover_waits(void) {
	return l1.ho.phase == L1_HO_LEAVING || l1.ho.phase == L1_HO_RETURNING;
}
/* Between the channels of a handover nothing is received or sent. */
static inline bool l1_handover_between(void) {
	return l1.ho.phase != L1_HO_OFF && !l1.dm;
}

/* l1_sched_camp.c: camped on the cell. */
void l1_camp(void);
void l1_queue_data(const struct gsm_l1_msg *m);
void uplink_tch(void);
void l1_tch_downlink(void);
/* LAPDm's, without a SACCH header. */
static inline void l1_fill_frame(uint8_t block[GSM_L1_BLOCK_BYTES]) {
	memset(block, 0x2b, GSM_L1_BLOCK_BYTES);
	block[0] = 1;
	block[1] = 3;
	block[2] = 1;
}
void l1_fill_uplink(struct l1_tx_slot *slot); /* a block of layer 1's own where layer 2 has none */
void l1_block_started(struct l1_tx_slot *slot, uint32_t last_fn);
void l1_camp_frame_tx(void);    /* the frame start before an uplink block: it goes to the DSP */
void l1_camp_frame_start(void); /* the mid-frame interrupt's first part: the uplink the next frame carries */
bool l1_rach_frame_ok(uint32_t fn);
void l1_cancel_rach(void);
void l1_tx_conf(uint8_t link_id);
void l1_read_burst_level(void);
/* The monitor of a packet channel's frame: its slots, for the next carrier of the round. */
void l1_packet_slots(unsigned int bank);
void l1_packet_monitor_start(void);
/* The monitor of a dedicated channel's frame: its slots, for l1_dedicated_monitor()'s channel. */
void l1_dedicated_slots(unsigned int bank, bool transmitting);
void l1_clear_neighbours(void);
struct gsm_l1_channel l1_dedicated_monitor(bool transmitting);
void l1_collect_monitor(void);
void l1_set_neighbours(const struct gsm_l1_msg *m);
void l1_read_monitors(const struct l1_mon_hist *h); /* TS0's uplink is a RACH frame in this configuration */
/* A free frame's neighbours in the idle round (up to three; 0 once the round has measured its
 * share: the frame measures the serving cell). */
unsigned int l1_nb_round_take(void);
#define L1_NB_SERVING UINT8_MAX /* in nb_slots: the slot measured the serving cell */
/* EL71 decoder selector 5, doc/hw/gsm-l1.md. For TN0 SDCCH/4
 * the scheduler arms the next burst on T3=31, four times per 408 frames. */
static inline bool l1_cbch_frame(uint32_t next, unsigned int first) {
	return next % 408u < 204u && next % 51u - first < 4u;
}

/* EL71 A098366C. Count from the rejected header, including missed periods. */
static inline bool l1_cbch_skipped(uint32_t next, uint32_t ended, unsigned pages) {
	return ended && next / 51u > ended / 51u && next / 408u - ended / 408u <= pages;
}

static inline bool l1_cbch_can_preempt(const struct l1_sched_state *s, uint32_t fn) {
	bool available = s->cbch_reserved;
	if (!available && s->cbch_period >= 2 && s->cbch_period <= 9 &&
	    s->cbch_period == s->si3_period && s->cbch_combined == s->si3_combined &&
	    s->ccch_mode == (s->cbch_combined ? GSM_L1_CCCH_COMBINED : GSM_L1_CCCH_NON_COMBINED)) {
		unsigned mf = ((fn % GSM_L1_HYPERFRAME) / 51u) % s->cbch_period;
		available = !(s->cbch_protected_mf & (1u << mf));
	}
	return s->cbch_enabled && s->cbch_tn && available &&
	       s->ccch_mode != GSM_L1_CCCH_NONE && !s->grant_wait && !s->rach_pending &&
	       !s->dm && !s->reset_wait && s->pdch_tn == GSM_L1_PDCH_NONE;
}

void l1_sched_camp_frame(unsigned int bank);

/* Applies a request from the thread side (scheduler context). */
void l1_sched_apply(struct gsm_l1_msg *m);

/* l1_pdch.c: the packet data channel. The blocks of the 52-frame multiframe: four frames from
 * every frame with fn % 13 in {0, 4, 8}; the frames with fn % 13 == 12 are idle. */
#define L1_PDCH_PERIOD 13u
/* L1 runs continuously. L1CTL names frames within a GSM hyperframe. */
static inline uint32_t l1_pdch_local_fn(uint32_t now, uint32_t air) {
	uint32_t delta = (air + GSM_L1_HYPERFRAME - now % GSM_L1_HYPERFRAME) % GSM_L1_HYPERFRAME;
	return now + delta - (delta >= GSM_L1_HYPERFRAME / 2u ? GSM_L1_HYPERFRAME : 0u);
}

static inline bool l1_pdch_wait_slot(uint32_t rts, uint32_t start) {
	return start < GSM_L1_HYPERFRAME && (int32_t)(l1_pdch_local_fn(rts, start) - rts) > 0;
}

bool l1_pdch_block_start(uint32_t fn);
/* The mid-frame step (next: the frame published now): the RTS_IND of the block start RTS_LEAD
 * frames on. Packet records have already been read at frame start (DSP facts 41, 53). */
void l1_pdch_frame_step(uint32_t next);
/* At the frame start: the DSP's mode started and ended, the block it decoded last, the uplink
 * record of the block two frames on, and the confirmation of the block sent. */
void l1_pdch_frame_start(void);
/* At every frame interrupt, in every mode: the staging words given back once a BB_OFF is taken. */
void l1_pdch_frame_any(void);
/* Whether the packet channel holds the DSP (its mode starting, on or ending): no other receive. */
bool l1_pdch_busy(void);
/* Whether the TPU frame runs on the channel's timeslot; then l1_pdch_window() is the mid-frame
 * step's window instead of the camp's. */
bool l1_pdch_moved(void);
/* It runs as asked for, with no command, change or end under way. */
bool l1_pdch_steady(void);
void l1_pdch_window(unsigned int bank);
/* l1_sched.c's PDCH_REQ and PDCH_UL_REQ; the channel off (at the start, back in idle). */
void l1_pdch_apply(const struct gsm_l1_msg *m);
void l1_pdch_reset(void);

/* Helpers shared by the steps. */
#define L1_LEVEL_NONE INT16_MIN /* no reading */
uint8_t l1_rxlev_of(int16_t level); /* of a monitor level in quarter dB, uncalibrated */

/*
 * The receive gains (l1_agc.c, l1_agc.h): l1_agc_load() at the layer's start reads the phone's
 * calibration once and puts every channel at the start-up gain; l1_agc_gain() is a channel's
 * state, l1_agc_measured() takes a level read at state used, moves the channel's state as the
 * stock does, unless it moved since used, and returns the reading's RXLEV. l1_agc_status(): 0 calibrated, -ENOENT or -EINVAL
 * (nominal gains; *bad_block_id the block at fault), 1 not loaded.
 */
void l1_agc_load(void);
void l1_agc_temperature(int dk);
struct l1_agc_src;
/* The EELITE blocks ids[0..n) into src[0..n); a block the index holds itself goes to copy[i]. */
void l1_find_blocks(const uint16_t *ids, unsigned int n, struct l1_agc_src *src, uint8_t (*copy)[16]);

/* A packet access's CHANNEL REQUEST (TS 44.018 table 9.1.8.1: 0111xxxx). */
static inline bool l1_packet_ra(uint8_t ra) {
	return (ra & 0xF0u) == 0x70u;
}

/*
 * The transmit power (l1_txpower.c, l1_txpwr.h). l1_tx_load() at the layer's start reads the
 * phone's transmit calibration and hands the AM loop's pairs to the RF telegrams. The level:
 * l1_tx_param() records the network's orders. l1_tx_dm_start() applies the assignment.
 * During a dedicated channel l1_tx_frame() applies the advance, snapshots the power
 * and steps toward the new target on the channel's scheduled frames.
 * l1_tx_pdch_param() records the packet channel's orders, which take effect at once,
 * l1_tx_pdch_power() its power parameters; l1_tx_pdch_pcl() is the level of a block that starts
 * (l1_pktpwr.h), from the levels of l1_tx_pdch_idle_level() and l1_tx_pdch_block_level().
 * l1_tx_window() when a window transmits on c at the level pcl: false when the band can't (no calibration for it),
 * the window is then left without its transmit; the ramp goes to the TPU at the next frame start
 * (l1_tx_frame_ramp()), as the stock writes it. l1_tx_battery() takes a battery reading and
 * l1_tx_temperature() a board temperature reading (thread); l1_tx_temp_info() what the report shows.
 */
int l1_tx_check(unsigned int *bad_block_id); /* 0 or -errno with the block's id */
void l1_tx_load(void);
void l1_tx_param(uint8_t pcl, uint8_t ta);
void l1_tx_pdch_param(uint8_t pcl, uint8_t ta);
void l1_tx_pdch_power(const struct gsm_l1_pdch_power *orders);
uint8_t l1_tx_pdch_pcl(uint8_t band, uint8_t tn);
struct l1_burst;
void l1_tx_pdch_idle_level(uint16_t power_x8, uint8_t paging_period);
void l1_tx_pdch_block_level(const struct l1_burst *bursts); /* its four */
uint8_t l1_tx_pdch_c(void); /* the filtered level C as RXLEV, 0xFF without one */
uint8_t l1_tx_pdch_n_avg_i(void); /* the cell's N_AVG_I */
void l1_tx_sacch_header(uint8_t block[GSM_L1_BLOCK_BYTES]);
void l1_tx_dm_start(void);
void l1_tx_frame(uint32_t fn);
bool l1_tx_window(struct gsm_l1_channel c, uint8_t pcl);
void l1_tx_frame_ramp(void);
void l1_tx_battery(int mv);
void l1_tx_temperature(int err, int dk); /* err: 0, or the reading's -errno */
void l1_tx_temp_info(int16_t *dk, uint8_t *state, uint8_t *status);
/*
 * The AFC start value (l1_afc.c): l1_afc_update() reads the VCXO temperature and works the value
 * out (thread: at the layer's start and for each FBSB_REQ); l1_afc_start() is the value to write
 * with the output enable (any context); l1_afc_info() what the report shows (enum l1_afc_status).
 */
void l1_afc_update(void);
uint16_t l1_afc_start(void);
void l1_afc_info(int16_t *dc, int32_t *f, uint8_t *status, uint8_t *mode);
/* gsm_l1_afc_trial(): an offset added to the model's correction from the next l1_afc_update(). */
void l1_afc_trial(int32_t offset);
int32_t l1_afc_trial_get(void);
/*
 * The AFC loop (l1_afc.c, interrupts; doc/hw/gsm-l1-rf.md fact 45): l1_afc_search_start() when a
 * search writes the start value; l1_afc_sync() with a found FCCH's frequency word (refused, or
 * accepted with its SCH); l1_afc_camp_start() when the camp starts, l1_afc_burst() with each
 * received burst (l1_sync_burst()), l1_afc_camp_frame() every camped frame with the state
 * (L1_AFC_TRACK_*): the idle camp, an access from its first burst until a channel or DM_REL, an
 * SDCCH, a traffic or the packet channel; due: the frame of the last two's update. The stock's
 * states, gains and intervals: gsm-l1-rf.md facts 40, 41, 46 and 55.
 * Those returning an AFCVAL return it with the output enable, 0 when there is none to write.
 */
void l1_afc_radio_start(void);
/* EL71 A0B22A50: the serving cell's level varies. */
bool l1_afc_level_varies(void);
void l1_afc_search_start(uint8_t band);
/* A handover's search goes on from the correction in use; back on the old cell it is that cell's
 * again. The AFCVAL to write, or 0. */
uint16_t l1_afc_handover_start(uint8_t band);
uint16_t l1_afc_handover_return(void);
uint16_t l1_afc_sync(int16_t freq);
void l1_afc_camp_start(uint8_t band, uint8_t n);
enum l1_sync_use {
	L1_SYNC_TIMING,  /* a BCCH burst of the idle camp: not for the AFC */
	L1_SYNC_IDLE,    /* one of the own paging block */
	L1_SYNC_CHANNEL, /* an access, an SDCCH, a traffic channel's SACCH and SID frame */
	L1_SYNC_TRAFFIC, /* a traffic channel's others: maybe not sent */
	L1_SYNC_PACKET,
};
bool l1_afc_burst(enum l1_sync_use use, uint16_t freq, uint16_t quality, uint16_t kind);
uint8_t l1_afc_state(bool *due); /* l1_sched.c */
uint16_t l1_afc_camp_frame(uint8_t state, uint8_t band, uint8_t n, bool due);
/* l1_camp.c: the words 0x87, 0x8C, 0x8F and 0x90 of the burst just received, for the AFC and the
 * timing; before the burst's level is taken. */
void l1_sync_burst(enum l1_sync_use use);
void l1_afc_slept(uint32_t frames); /* as l1_timing_slept() */
void l1_afc_track_info(struct gsm_l1_afc_track_info *out);
/*
 * The downlink timing (l1_camp.c, l1_timing.h; doc/hw/gsm-l1.md facts 26-27):
 * l1_timing_camp_start() when a camp starts, l1_timing_channel_restart() when a dedicated channel
 * is assigned, l1_timing_camp_frame() at every camped mid-frame interrupt after the camp's step
 * (state: the AFC's; n: the paging period).
 */
void l1_timing_camp_start(void);
void l1_timing_channel_restart(void);
void l1_timing_camp_frame(uint8_t state, uint8_t n);
/* The frames an SCCU sleep skipped count towards the update (one per paging period, slept or not). */
void l1_timing_slept(uint32_t frames);
void l1_timing_info(int16_t *last, uint16_t *samples, uint32_t *moves, int32_t *moved);
/*
 * The Bright 6PLA's sub-range (l1_afc.c, l1_afc.h): l1_subrange_start() at each radio start once
 * the transceiver is known (thread), before l1_afc_update(); l1_subrange_camp() at every mid-frame
 * interrupt with whether the layer is camped, l1_subrange_measured() for each update of the AFC
 * loop while camped (interrupt); l1_subrange_save() from gsm_l1_work() (thread) writes a move
 * into EEFULL 5436; gsm_l1_subrange() what the report shows; l1_subrange_step() a move for tests.
 */
void l1_subrange_start(void);
void l1_subrange_camp(bool camped);
void l1_subrange_measured(void);
void l1_subrange_save(void);
/* The AFC learning (l1_afc.c, gsm-l1-rf.md facts 48-49): l1_afc_temperature() with the thread's
 * 30 s reading (the model again), l1_afc_serving_level() with the camp's first level of the cell in
 * each paging period, in eighths of a dB (interrupt; only differences count), l1_afc_learn_save_now() from gsm_l1_work() (a sample's EEFULL write). */
void l1_afc_temperature(int err, int dk);
void l1_afc_serving_level(uint16_t eighths);
void l1_afc_learn_save_now(void);
/* The uplink's power control level whenever it is set or stepped (the drift predictor's index). */
void l1_afc_tx_level(uint8_t pcl);
int l1_subrange_step(int dir);
int l1_afc_learn_request(void);
void l1_subrange_info(struct gsm_l1_subrange_info *out);
/* The camp's reporting period starts at fn (l1_camp.c). */
bool l1_report_period_start(uint32_t fn);
/* Transmitting allowed (gsm_l1_set_transmit()): the requests that transmit and the TXON window. */
extern volatile bool l1_tx_allowed;
int l1_agc_status(unsigned int *bad_block_id);
uint16_t l1_agc_gain(struct gsm_l1_channel c);
uint8_t l1_agc_measured(struct gsm_l1_channel c, uint16_t used, int16_t level);
uint8_t l1_agc_mean(struct gsm_l1_channel c, uint16_t used, int16_t level);
/* The scan's reading, which moves the gain as well: its share of the channel's mean, or
 * L1_SCAN_NONE; and the RXLEV of that mean. early: one of the first two passes. */
#define L1_SCAN_NONE UINT16_MAX
uint16_t l1_agc_scanned(struct gsm_l1_channel c, uint16_t used, int16_t level, bool early);
uint8_t l1_agc_scan_rxlev(uint16_t mean);
/* The state after a level read at used, the state a carrier starts at from another's, and the
 * power (-dBm x 8) of a level: none changes the channel's own state. */
uint16_t l1_agc_moved(struct gsm_l1_channel c, uint16_t used, int16_t level);
uint16_t l1_agc_start(struct gsm_l1_channel c, uint16_t from);
uint16_t l1_agc_power(struct gsm_l1_channel c, uint16_t used, int16_t level);
uint8_t l1_agc_rxlev(int32_t power_x8);
bool l1_agc_on(void);
#define L1_MON_REGION (4u * (l1.frames & 1u)) /* of the window being published */

/*
 * Ciphering (l1_dsp.c): l1_cipher_key() notes the key (any context); l1_cipher_poll() sends
 * it from the frame interrupt when pipe 2 is free, true when nothing is pending.
 */
void l1_cipher_key(uint8_t algo, const uint8_t key[GSM_L1_KEY_BYTES], uint8_t len);
bool l1_cipher_poll(void);

