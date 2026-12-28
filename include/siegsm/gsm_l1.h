/* SPDX-License-Identifier: MIT */
/*
 * GSM layer 1 as the upper layers see it: a small set of messages over two queues. The thread
 * side (gsm_l1_start(), gsm_l1_request(), gsm_l1_work()) runs in the telephony task; the frame
 * scheduler behind it runs from the TPU frame interrupt and drives the RF chip, the DSP's GSM
 * firmware and the AFC (doc/hw/gsm-l1*.md). One user: services/telephony.
 *
 * The channel, block and frame vocabulary is L1CTL's (OsmocomBB l1ctl_proto.h), so that the
 * bridge to OsmocomBB's layer23 is a translation and not a conversion.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GSM_L1_BLOCK_BYTES 23u
#define GSM_L1_PDCH_MAX    54u

/* Padded L1CTL octets for the DSP's coding indices (gsm-l1-dsp.md fact 47). */
static inline uint8_t gsm_l1_pdch_bytes(unsigned int coding) {
	static const uint8_t bytes[] = {23, 34, 40, 54};
	return coding < 4 ? bytes[coding] : 0;
}

static inline int gsm_l1_pdch_coding(size_t len) {
	for (int i = 0; i < 4; i++)
		if (len == gsm_l1_pdch_bytes(i))
			return i;
	return -1;
}

#define GSM_L1_PM_MAX      12u /* measurements in one PM_IND */
#define GSM_L1_NEIGH_MAX   12u /* results in one NEIGH_PM_IND */
#define GSM_L1_NEIGH_LIST  64u /* one complete L1CTL measurement list */
#define GSM_L1_KEY_BYTES   16u
#define GSM_L1_BSIC_NONE   0xFFu
#define GSM_L1_QUEUE_DEPTH 16u /* requests waiting for the scheduler */

/* EELITE 299 monitor ranges (doc/hw/gsm-l1-calibration.md). */
uint16_t gsm_l1_band_mask(void);

/* Bands, in the order of the RF scan table (l1hw_rf_channel()). */
enum gsm_l1_band {
	GSM_L1_BAND_GSM900 = 0,
	GSM_L1_BAND_DCS1800 = 1,
	GSM_L1_BAND_PCS1900 = 2,
	GSM_L1_BAND_GSM850 = 3,
};
#define GSM_L1_BAND_ANY 0xFFu /* a power scan over all bands */

/* CCCH mode, as L1CTL_CCCH_MODE_*: no CCCH, non-combined, or combined with SDCCH/4. */
enum gsm_l1_ccch_mode {
	GSM_L1_CCCH_NONE = 0,
	GSM_L1_CCCH_NON_COMBINED = 1,
	GSM_L1_CCCH_COMBINED = 2,
};

/* chan_nr as L1CTL has it (08.58 channel numbers): BCCH, CCCH (PCH + AGCH), SDCCH/4 sub-channel s,
 * SDCCH/8 s (timeslot 0), and TCH/F with its SACCH on timeslot tn. */
#define GSM_L1_CHAN_BCCH    0x80u
#define GSM_L1_CHAN_CCCH    0x90u
#define GSM_L1_CHAN_CBCH8   0xd0u /* | tn: Osmocom CBCH over SDCCH/8 */
#define GSM_L1_CHAN_CBCH4   0xc8u /* Osmocom CBCH over SDCCH/4 */
#define GSM_L1_CHAN_SDCCH4(s) (0x20u | ((s) << 3))
#define GSM_L1_CHAN_SDCCH8(s) (0x40u | ((s) << 3))
#define GSM_L1_CHAN_TCHH(s)   (0x10u | ((s) << 3))
#define GSM_L1_CHAN_TCHF      0x08u /* | tn: full rate, signalled as speech; its FACCH and SACCH
                                    * carry the blocks, the speech frames stay in the DSP */
#define GSM_L1_LINK_SACCH   0x40u /* link_id bit: the slow associated control channel */

/* A packet data channel (GPRS) on timeslot 0xFF: none. Data blocks use CS-1 through CS-4. */
#define GSM_L1_HYPERFRAME 2715648u
#define GSM_L1_PDCH_NONE 0xFFu

static inline uint8_t gsm_l1_pdch_slot(uint8_t mask, uint8_t current) {
	if (current < 8 && (mask & (1u << current)))
		return current;
	return mask ? (uint8_t)__builtin_ctz(mask) : GSM_L1_PDCH_NONE;
}

/* What a DATA_IND's fire_crc says: 0 the block passed, 1 the DSP flagged it. */
#define GSM_L1_CRC_OK   0u
#define GSM_L1_CRC_BAD  1u

/* FBSB_CONF results. */
enum gsm_l1_fbsb_result {
	GSM_L1_FBSB_OK = 0,
	GSM_L1_FBSB_NOT_FOUND = 1, /* no FCCH on the channel */
	GSM_L1_FBSB_BAD_SCH = 2,   /* FCCH found, the SCH did not decode */
	GSM_L1_FBSB_TIMEOUT = 3,   /* the request's frame budget ran out */
};

enum gsm_l1_msg_type {
	/* requests (thread side to the scheduler) */
	GSM_L1_RESET_REQ,
	GSM_L1_PM_REQ,
	GSM_L1_FBSB_REQ,
	GSM_L1_CCCH_MODE_REQ,
	GSM_L1_RACH_REQ,
	GSM_L1_DM_EST_REQ,
	GSM_L1_DM_REL_REQ,
	GSM_L1_DATA_REQ,
	GSM_L1_PARAM_REQ,
	GSM_L1_CRYPTO_REQ,
	GSM_L1_NEIGH_PM_REQ,
	GSM_L1_PDCH_REQ,
	GSM_L1_PDCH_UL_REQ,
	GSM_L1_PDCH_PARAM_REQ,
	GSM_L1_TCH_MODE_REQ,
	GSM_L1_DM_FREQ_REQ,
	GSM_L1_CBCH_REQ,
	GSM_L1_HANDOVER_REQ,
	/* confirmations and indications (the scheduler to the thread side) */
	GSM_L1_RESET_CONF,
	GSM_L1_PM_IND,
	GSM_L1_FBSB_CONF,
	GSM_L1_RACH_CONF,
	GSM_L1_DATA_CONF,
	GSM_L1_DATA_IND,
	GSM_L1_NEIGH_PM_IND,
	GSM_L1_PDCH_DL_IND,
	GSM_L1_PDCH_RTS_IND,
	GSM_L1_PDCH_UL_CONF,
	GSM_L1_TCH_PERIOD_IND,
	GSM_L1_HANDOVER_IND,
	GSM_L1_NEIGH_ID_IND,
};

/*
 * A handover to another cell (TS 44.018 3.4.4; doc/hw/gsm-l1.md "Handover"), as steps of
 * HANDOVER_REQ: SYNC, and on HANDOVER_IND FOUND an ACCESS if the phone may not transmit there
 * without one, then PARAM_REQ and DM_EST_REQ as for an assignment. KEEP once the new channel's link
 * is up, or RETURN, from any point in between, and the old channel's DM_EST_REQ.
 */
enum gsm_l1_handover_step {
	GSM_L1_HANDOVER_SYNC,    /* leave the channel and find the cell with bsic, within timeout_frames */
	GSM_L1_HANDOVER_ACCESS,  /* the channel DM_EST_REQ gives next starts with access bursts and
	                          * nothing else goes out: four of them, or until ADVANCE */
	GSM_L1_HANDOVER_ADVANCE, /* the network's timing advance: normal bursts from now on */
	GSM_L1_HANDOVER_KEEP,    /* the old cell is forgotten */
	GSM_L1_HANDOVER_RETURN,  /* back on the old cell's frames, no channel */
};
enum gsm_l1_handover_event {
	GSM_L1_HANDOVER_FOUND,
	GSM_L1_HANDOVER_FAILED,  /* no such cell; layer 1 waits for RETURN */
	GSM_L1_HANDOVER_STARTED, /* the first access burst goes out */
	GSM_L1_HANDOVER_SENT,    /* the four did, normal bursts follow */
};

static inline bool gsm_l1_gsm900_arfcn(uint16_t arfcn) {
	return arfcn <= 124u || (arfcn >= 975u && arfcn <= 1023u);
}

struct gsm_l1_channel {
	uint8_t band; /* enum gsm_l1_band */
	uint16_t arfcn;
};

/* Internal queue representation. A full list fits beside a hopping assignment
 * without enlarging every interrupt message. */
static inline uint16_t gsm_l1_neigh_slot(struct gsm_l1_channel c, uint8_t tn) {
	return (uint16_t)((c.arfcn & 1023u) | ((c.band & 3u) << 10) | ((tn & 7u) << 12));
}

struct gsm_l1_meas {
	struct gsm_l1_channel c;
	uint8_t rxlev; /* 0..63, RXLEV */
};

struct gsm_l1_neigh {
	struct gsm_l1_channel c;
	uint8_t tn;
	uint8_t rxlev;
};

/* The last of a series of indications (PM_IND). */
#define GSM_L1_F_LAST 0x01u
/* RACH_CONF: the burst was not sent. A circuit retry is cancelled on assignment or release. A
 * packet access's CHANNEL REQUEST still waiting when a
 * packet channel is established belongs to an access that is over (TS 44.018 3.5.2.1.2: a
 * downlink assignment aborts it), and is dropped. */
#define GSM_L1_F_DROPPED 0x02u

/* A zero-initialized assignment uses the BCCH. ARFCN 0 is a valid explicit carrier. */
struct gsm_l1_assignment {
	struct gsm_l1_channel carrier;
	bool fixed;
	uint8_t count, hsn, maio; /* count > 0 selects a single-band mobile allocation */
	uint16_t ma[64];
};

/* TS 44.018 channel mode to TCH_26 CHT (gsm-l1-dsp.md facts 34, 50).
 * Signalling on TCH/F uses the same FACCH and SACCH as full-rate speech. */
static inline unsigned int gsm_l1_tch_type(uint8_t mode) {
	switch (mode) {
	case 0:
	case 1:
		return 1;
	case 0x21:
		return 2;
	default:
		return 0;
	}
}

static inline bool gsm_l1_half_rate(uint8_t nr) {
	return (nr & 0xf0u) == GSM_L1_CHAN_TCHH(0);
}

static inline bool gsm_l1_traffic(uint8_t nr) {
	return (nr & 0xf8u) == GSM_L1_CHAN_TCHF || gsm_l1_half_rate(nr);
}

/* GSM 08.58 encodes the TCH/H subchannel in bit 3. The EL71 scheduler
 * uses it in place of the low TN bit for the SACCH phase. */
static inline unsigned int gsm_l1_tch_phase(uint8_t nr, unsigned int tn) {
	return gsm_l1_half_rate(nr) ? (tn & 6u) | ((nr >> 3) & 1u) : tn;
}

static inline unsigned int gsm_l1_channel_type(uint8_t nr, uint8_t mode) {
	if (gsm_l1_half_rate(nr))
		return mode <= 1u ? 9u : 0u;
	return gsm_l1_tch_type(mode);
}

#define GSM_L1_PDCH_TA_KEEP    0x7Fu
#define GSM_L1_PDCH_TA_NONE    0xFFu
#define GSM_L1_PDCH_TAI_NONE   0xFFu
#define GSM_L1_PDCH_POWER_KEEP 0xFFu

/* An uplink block this short is no block: its octets go out as four access bursts, eight bits, or
 * eleven with the last three in the second octet (TS 44.060 11.2.2). */
#define GSM_L1_PDCH_ACCESS_MAX 2u

/* The packet uplink's power parameters (TS 45.008 10.2.1), as the network codes them.
 * GSM_L1_PDCH_POWER_KEEP leaves an alpha or gamma as it is, and in cell_alpha all of the cell's. */
struct gsm_l1_pdch_power {
	uint8_t alpha, gamma[8];
	uint8_t cell_alpha, t_avg_w, t_avg_t, pb, pc_meas_chan, n_avg_i;
};

struct gsm_l1_msg {
	uint8_t type; /* enum gsm_l1_msg_type */
	uint8_t flags;
	union {
		/* PM_REQ: channels from..to (inclusive) of the band, or of every band with
		 * GSM_L1_BAND_ANY (from and to ignored). Answered by PM_INDs, the last flagged. */
		struct {
			uint8_t band;
			uint16_t from, to;
		} pm_req;
		struct {
			uint8_t n;
			struct gsm_l1_meas m[GSM_L1_PM_MAX];
		} pm_ind;
		/* FBSB_REQ: find the cell's FCCH and SCH and camp on it. timeout_frames bounds the
		 * search (0: the scheduler's default). */
		struct {
			struct gsm_l1_channel cell;
			uint8_t ccch_mode;
			uint32_t probe_token; /* nonzero: idle FCCH probe only, keep camp */
			uint16_t timeout_frames;
		} fbsb_req;
		struct {
			struct gsm_l1_channel cell;
			uint8_t result; /* enum gsm_l1_fbsb_result */
			uint8_t bsic;
			uint32_t fn; /* of the frame after the SCH burst */
			int16_t freq_err; /* Hz, the FCCH result's frequency word */
			uint32_t probe_token;
			int8_t probe_carrier; /* 1 detected, 0 absent, -1 interrupted */
		} fbsb_conf;
		struct {
			uint8_t mode; /* enum gsm_l1_ccch_mode */
		} ccch_mode;
		struct {
			struct gsm_l1_channel cell;
			uint8_t tsc, tn;
			bool enabled;
			bool paging_update;
			uint8_t period, combined;
			uint16_t protected_mf;
			/* with paging_update, for layer 1's DRX: the own paging block and the one extended
			   paging adds, multiframe * blocks a multiframe + CCCH block */
			uint16_t paging_block, paging_extended;
			uint8_t skip_pages;
			uint32_t skip_fn; /* nonzero: end this page early, keeping the configuration */
		} cbch;
		/* RACH_REQ: an access burst with ra in the frame now + offset (L1CTL's convention:
		 * the frame that is starting when the scheduler takes the request, plus offset).
		 * combined: the channel is in combined configuration. */
		struct {
			uint8_t ra;
			uint16_t offset;
			uint8_t combined;
		} rach_req;
		struct {
			uint32_t fn; /* the frame the burst went out in */
			uint8_t ra; /* channel request actually transmitted */
			uint8_t combined;
		} rach_conf;
		/* DM_EST_REQ: a dedicated channel on the serving cell from the next block boundary.
		 * chan_nr names it (SDCCH/4 or SDCCH/8 sub-channel), tsc its training sequence. */
		struct {
			struct gsm_l1_assignment assignment;
			uint8_t chan_nr;
			uint8_t tsc;
			uint8_t tch_mode; /* TS 44.018 channel mode */
			uint8_t cipher;   /* 0: off, else the A5 algorithm number */
			uint8_t key[GSM_L1_KEY_BYTES];
			uint8_t key_len;  /* bytes of key that count (8 for A5/1, A5/3) */
		} dm_est;
		struct {
			struct gsm_l1_assignment assignment;
			uint16_t fn; /* starting time modulo 42432 */
			uint8_t tsc;
		} dm_freq;
		uint8_t tch_mode; /* TCH_MODE_REQ */
		struct {
			uint8_t chan_nr;
		} dm_rel;
		/* DATA_REQ: an uplink block for the channel; link_id bit GSM_L1_LINK_SACCH picks the
		 * SACCH. DATA_CONF follows once it went out. */
		struct {
			uint8_t chan_nr;
			uint8_t link_id;
			uint8_t block[GSM_L1_BLOCK_BYTES];
		} data_req;
		struct {
			uint8_t chan_nr;
			uint8_t link_id;
		} data_conf;
		uint8_t tch_period_chan; /* TCH_PERIOD_IND: RXQUAL ready for the next SACCH */
		struct {
			uint8_t chan_nr;
			uint8_t link_id;
			struct gsm_l1_channel cell; /* carrier of the received block */
			uint32_t fn; /* the block's first burst */
			uint8_t rx_level;
			uint8_t snr;       /* the equaliser's metric, as the DSP reports it */
			uint8_t num_biterr;
			uint8_t fire_crc; /* GSM_L1_CRC_* */
			uint8_t block[GSM_L1_BLOCK_BYTES];
		} data_ind;
		/* PARAM_REQ: timing advance (0..63, 0x7f retains it) and power level for the uplink bursts. */
		struct {
			uint8_t timing_advance;
			uint8_t tx_power;
		} param;
		/* PDCH_PARAM_REQ: the same for the packet channel and its access bursts, kept apart from
		 * the dedicated channel's. Until a timing advance comes after GSM_L1_PDCH_TA_NONE, the
		 * channel sends access bursts alone (TS 45.010 6.5.2). */
		struct gsm_l1_pdch_param {
			uint8_t timing_advance; /* 0..63, GSM_L1_PDCH_TA_KEEP or GSM_L1_PDCH_TA_NONE */
			uint8_t tx_power;       /* the level of MS_TXPWR_MAX_CCH, or GSM_L1_PDCH_POWER_KEEP */
			bool has_power;
			struct gsm_l1_pdch_power power;
			/* The continuous timing advance on the PTCCH of timeslot tn: the index the
			 * network gave (0..15) or GSM_L1_PDCH_TAI_NONE; wide: access bursts of 11 bits.
			 * It ends with GSM_L1_PDCH_TA_NONE. The advances received replace
			 * timing_advance. */
			bool has_ptcch;
			struct {
				uint8_t index, tn;
				bool wide;
			} ptcch;
			/* starts: an assignment's values, which hold from the frame start_fn on, as the
			 * PDCH_REQ for that frame does; one that cancels the change cancels them. */
			bool starts;
			uint32_t start_fn;
		} pdch_param;
		/* CRYPTO_REQ: ciphering on the dedicated channel. */
		struct {
			uint8_t chan_nr;
			uint8_t algo; /* 0: off, else the A5 algorithm number */
			uint8_t key[GSM_L1_KEY_BYTES];
			uint8_t key_len;
		} crypto;
		struct {
			uint8_t n;
			uint16_t slots[GSM_L1_NEIGH_LIST];
		} neigh_pm_req;
		struct {
			uint8_t n;
			struct gsm_l1_neigh cells[GSM_L1_NEIGH_MAX];
		} neigh_pm_ind;
		/* NEIGH_ID_IND, on a traffic or packet channel: a cell of the measurement list searched for, one after
		 * the other of the six strongest; bsic GSM_L1_BSIC_NONE: not found. */
		struct {
			struct gsm_l1_channel cell;
			uint8_t bsic;
		} neigh_id;
		/* PDCH_REQ: the packet data channel on tn of the serving cell (tn GSM_L1_PDCH_NONE: off),
		 * tsc its training sequence. uplink: the upper layers want RTS_INDs (an uplink TBF).
		 * While it runs, the BCCH and CCCH are not received: the DSP's packet mode carries the
		 * channel, every block of it (doc/hw/gsm-l1-dsp.md facts 38-43). */
		struct {
			struct gsm_l1_assignment assignment;
			uint8_t tn;
			uint8_t tsc;
			uint8_t uplink;
			uint8_t ul_ref; /* L1CTL uplink TBF reference, independent of downlink TBFs */
			bool usf_assigned; /* false for single-block access or downlink only */
			uint8_t usf;
			/* Absolute TBF starting time, UINT32_MAX if immediate. The channel stays as it is
			 * until that frame, polls are answered on it, and a block is sent on the one that
			 * its frame belongs to. */
			uint32_t start_fn;
			/* changes: the channel only until change_fn, for which an order was given before
			 * and comes again after this one. Without it an immediate order cancels a change. */
			bool changes;
			uint32_t change_fn;
		} pdch_req;
		/* PDCH_UL_REQ: a block for the one that starts at fn, one of the RTS_IND's. */
		struct {
			uint8_t tn;
			uint32_t fn;
			uint8_t len;
			uint8_t block[GSM_L1_PDCH_MAX];
		} pdch_ul;
		/* PDCH_DL_IND: a block received, its first frame, and the USF of its header. */
		struct {
			uint8_t tn;
			uint32_t fn;
			uint8_t usf;
			uint8_t rx_level;
			uint8_t snr;
			uint16_t num_biterr; /* of 456 */
			uint8_t fire_crc; /* GSM_L1_CRC_* */
			uint8_t len;
			uint8_t block[GSM_L1_PDCH_MAX];
		} pdch_dl;
		/* PDCH_RTS_IND: the next block the layer can transmit starts at fn (a PDCH_UL_REQ for
		 * it is taken until the frame before), with the USF of the block received last: the
		 * upper layers transmit only when it is theirs. */
		struct {
			uint8_t tn;
			uint32_t fn;
			uint8_t usf;
		} pdch_rts;
		struct {
			uint8_t step; /* enum gsm_l1_handover_step */
			struct gsm_l1_channel cell;
			uint8_t bsic;
			uint16_t timeout_frames;
			uint8_t reference;
			bool until_advance;
			uint8_t timing_advance;
		} handover;
		struct {
			uint8_t event; /* enum gsm_l1_handover_event */
			/* FOUND: the frame the new cell is in, and how much later than one of the old cell's
			 * its frames start (0..9999 eighths of a bit), numbered `frames` further on. */
			uint32_t fn, frames;
			uint16_t ticks;
		} handover_ind;
		/* PDCH_UL_CONF: the block went out, its four bursts over. */
		struct {
			uint8_t tn;
			uint32_t fn;
			uint8_t len;
			uint8_t block[GSM_L1_PDCH_MAX];
		} pdch_conf;
	};
};

typedef void (*gsm_l1_indication_t)(void *ctx, const struct gsm_l1_msg *ind);

/*
 * Boots a session: the RF pins and rails, the AFC, the TPU with its frame interrupt and the
 * DSP's GSM set-up (the scheduler idle). cb gets the indications, from gsm_l1_work(). 0 or a
 * negative errno; -EBUSY when a session is already up.
 */
int gsm_l1_start(gsm_l1_indication_t cb, void *ctx);
/* Ends the session: the scheduler stops, the receiver and the DSP go off, layer 1 gives
 * up the mixed-signal domain's PLL (l1hw_clock_ms_pll()). Requests queued are dropped. */
void gsm_l1_stop(void);

/*
 * With transmitting off, RACH_REQ, DM_EST_REQ, DATA_REQ, PDCH_REQ and PDCH_UL_REQ are refused with
 * -EPERM and the scheduler programs no transmit window. It is on by default, but in a
 * SIEGSM_RECEIVE_ONLY build, whose SIM is read-only too (gsm_l1_sim()). When transmitting, each
 * burst's power is the stock's from the phone's own calibration (doc/hw/gsm-l1-calibration.md facts
 * 27-38).
 *
 * gsm_l1_set_transmit() changes that at run time (the owner's setting, services/telephony,
 * decisions D38): on only when gsm_l1_transmit_check() passes, the phone's transmit calibration
 * blocks present and sane (EELITE 1-3, 5, 6, 7, 15 version 'K', 27; 4 optional), else its -ENOENT
 * or -EINVAL and *block_id the block at fault; off always.
 */
int gsm_l1_transmit_check(unsigned int *block_id);
int gsm_l1_set_transmit(bool on);
bool gsm_l1_transmit_on(void);
/* A build that may never transmit, whatever the setting: opt in with SIEGSM_RECEIVE_ONLY. No FW89
 * image sets it. */
#ifdef SIEGSM_RECEIVE_ONLY
#define GSM_L1_RECEIVE_ONLY 1
#else
#define GSM_L1_RECEIVE_ONLY 0
#endif

/*
 * Queues a request; the scheduler takes it at a frame start. RESET_REQ puts the scheduler back
 * to idle and is answered by RESET_CONF, the others by their own confirmations. 0, -ENOTCONN
 * before gsm_l1_start(), -ENOBUFS when the queue is full, -EINVAL for an unknown type, -EPERM for
 * a transmitting one when GSM_L1_RECEIVE_ONLY.
 */
int gsm_l1_request(const struct gsm_l1_msg *req);
/* Waits up to timeout_ms for indications and passes each to the callback: how many. */
unsigned int gsm_l1_work(unsigned timeout_ms);

/*
 * Whether a power measurement can be asked of the channel: PM_REQ scans from..to of one band
 * and reports only the channels of its table, so a caller that must account for every ARFCN of
 * a range (L1CTL has layer23 wait for each) asks this first and answers the rest itself.
 */
bool gsm_l1_pm_channel(const struct gsm_l1_channel *c);

/*
 * The cell the layer is camped on (after FBSB_REQ's confirmation, until RESET_REQ), with its
 * BSIC, the frame number and the frequency error in Hz (each pointer may be NULL): false
 * in any other state. Not atomically with the frame interrupts.
 */
bool gsm_l1_camped(struct gsm_l1_channel *cell, uint8_t *bsic, uint32_t *fn, int16_t *freq_err);
/* The scheduler rechecks eligibility on receipt. */
bool gsm_l1_can_probe(struct gsm_l1_channel target);

/*
 * The last search's attempts, for diagnostics: the FCCH result's start word and the frame cut
 * it caused (the tick, the TPU counter at the cut, whether the cut had to go to the next frame),
 * then the SCH's: the frames waited, the result reads, the result words, and how the attempt
 * ended (enum gsm_l1_fbsb_result; 0xFF while it runs). attempt counts from 0: false when the
 * search did not get that far.
 */
struct gsm_l1_fbsb_trace {
	uint16_t start;
	uint16_t tick;
	uint16_t counter;
	uint8_t late;
	uint8_t count;
	uint8_t reads;
	uint16_t result[4];
	int16_t position;
	uint8_t outcome;
	uint16_t gain;       /* the receive gain state of the FCCH search (gsm-l1-rf.md fact 11) */
	uint16_t fc_quality; /* the FCCH result's quality and frequency words (gsm-l1-dsp.md fact 12) */
	int16_t fc_freq;
	uint16_t afc; /* the AFCVAL (with its output enable) the AFC loop wrote after this try's FCCH, else 0 */
};
bool gsm_l1_fbsb_trace(unsigned int attempt, struct gsm_l1_fbsb_trace *out);

/*
 * The receiver's set-up, for diagnostics: the calibration (0 read from the phone's EELITE, else
 * a negative errno with the block at fault, nominal gains then; 1 not read yet), the AFC value
 * with its output enable as written, and a channel's current receive gain state.
 */
struct gsm_l1_rx_info {
	int cal;
	unsigned int cal_block;
	uint16_t afc;
	uint16_t cell_gain; /* the serving cell's gain state and the last RXLEV reported for it */
	uint8_t rxlev;
	uint8_t tx_power; /* the power control level the bursts take (PCL, before the band's limits; it */
	uint8_t tx_ta;    /* moves to the ordered one in 2 dB steps on a channel) and the timing advance */
	/* The ramp's temperature state (doc/hw/gsm-l1-calibration.md fact 28): the last reading in
	 * 0.1 K (0 when none), the state, and why the state is held at 0 when it is. */
	int16_t temp_dk;
	uint8_t temp_state;
	uint8_t temp_status; /* enum gsm_l1_temp */
	/* The AFC start value (doc/hw/gsm-l1-rf.md facts 27-33), worked out at the layer's start and
	 * for each cell search: the VCXO temperature then (0.1 C), the model's correction, why the
	 * value is the fixed 0x4800 when it is (gsm_l1_afc_name), and EEFULL 5437's output mode. */
	int16_t afc_dc;
	int32_t afc_correction;
	uint8_t afc_status;
	uint8_t afc_mode;
	int32_t afc_trial; /* gsm_l1_afc_trial()'s offset, 0 normally */
};
const char *gsm_l1_afc_name(uint8_t status);
/*
 * The Bright 6PLA's crystal sub-range (FW89: doc/hw/gsm-l1-rf-bright6pla.md facts 25-27), for
 * diagnostics: R7's since the radio started and the one the next start takes (they differ once
 * the camp's watch has moved it), the range allowed, the calibrated one, what the sub-range adds
 * to the AFC's correction, the watch's AFCVAL mean, its updates, the AFCVAL window, whether the
 * layer is camped and the moves so far. status: gsm_l1_subrange_name(); everything else is 0
 * unless it is "ok".
 */
enum gsm_l1_subrange_status {
	GSM_L1_SUBRANGE_OK,
	GSM_L1_SUBRANGE_OFF, /* not the Bright 6PLA */
	GSM_L1_SUBRANGE_NO_STEP,
	GSM_L1_SUBRANGE_NO_RANGE,
	GSM_L1_SUBRANGE_NO_CURVE,
};
struct gsm_l1_subrange_info {
	uint8_t status; /* enum gsm_l1_subrange_status */
	uint16_t applied, next, low, high, calibrated;
	int32_t offset;
	uint16_t mean, age, window_low, window_high;
	bool camped;
	uint32_t moves;
	/* EEFULL 5436 +0x12 as layer 1 last wrote or read it, the writes since the phone started and
	 * the last write's result (0 or a negative errno, l1hw_cal_eefull_write()) */
	uint16_t saved;
	uint32_t saves;
	int32_t save_err;
};
void gsm_l1_subrange(struct gsm_l1_subrange_info *out);
/*
 * Moves the sub-range for the next radio start one step up (dir > 0) or down, as the camp's
 * watch does (it is saved to EEFULL 5436 the same way): for tests and diagnostics. 0, -ERANGE at
 * the range's end, -ENODEV without the Bright's sub-range.
 */
int gsm_l1_subrange_step(int dir);
/*
 * The AFC learning takes a sample at the next idle camp update, without its hold-off and
 * conditions, and writes it into EEFULL 5439 +0x34 as a sample is written (with the same checks):
 * for tests of that write. 0, -ENODEV when the learning didn't load 5439.
 */
int gsm_l1_afc_learn(void);
const char *gsm_l1_subrange_name(uint8_t status);
/*
 * A hardware test of the receiver's frequency (doc/hw/gsm-l1-rf-bright6pla.md, "Hardware test"):
 * offset, in the oscillator model's units, is added to the model's correction before the curve
 * for the cell searches from now on (0 ends it). The AFC is written when the next search starts.
 */
void gsm_l1_afc_trial(int32_t offset);
/*
 * The AFC loop (doc/hw/gsm-l1-rf.md facts 37-45), for diagnostics: the stock's state (0x0B the
 * search, 0x0D the idle camp, 0 none yet), the AFCVAL it wrote last with its output enable (0 none
 * since the search started), the correction the search started from and the loop's now (the
 * curve's unit), the last update's measurement (the DSP's frequency words' mean, Hz) and its
 * number of words, the gain index, the paging period it runs at (multiframes), and the updates
 * and large measurements (at least 150 Hz) since the layer started.
 */
#define GSM_L1_AFC_TRACK_SEARCH 0x0Bu
#define GSM_L1_AFC_TRACK_IDLE   0x0Du
#define GSM_L1_AFC_TRACK_ACCESS 0x0Eu /* an access, from its first burst */
#define GSM_L1_AFC_TRACK_TRAFFIC   0x0Fu
#define GSM_L1_AFC_TRACK_DEDICATED 0x10u /* an SDCCH */
#define GSM_L1_AFC_TRACK_PACKET    0x11u
struct gsm_l1_afc_track_info {
	uint8_t state;
	uint16_t afc;
	int32_t base, correction;
	int16_t x;
	uint16_t samples;
	uint8_t index, n;
	uint32_t updates, large;
	/* The downlink timing of the idle camp or the channel (doc/hw/gsm-l1.md facts 26-27): the
	 * last update's mean timing word (TPU ticks) and its number of words, the updates that moved
	 * the frame and the ticks they moved it by, since the layer started. */
	int16_t timing;
	uint16_t timing_samples;
	uint32_t timing_moves;
	int32_t timing_moved;
	/* The start value the next search takes (the stock's learned A8F1D658, without the trial
	 * offset; doc/hw/gsm-l1-rf.md fact 47) and its moves since the radio started. */
	int32_t start;
	uint32_t start_moves;
	/* The learning (doc/hw/gsm-l1-rf.md facts 48-49): samples taken since the layer started,
	 * EEFULL 5439's sample count (+0x35) and fit count (+0x44) in RAM, the last update's
	 * conditions (0x7FD: all held), the serving level's variability (the stock's A8F1E764), the
	 * sums' writes into 5439 +0x34 and the last one's result (0 or a negative errno). */
	uint32_t learn_samples;
	uint8_t learn_count;
	uint16_t learn_fits, learn_cond, learn_var;
	uint32_t learn_saves;
	int32_t learn_save_err;
};
void gsm_l1_afc_track(struct gsm_l1_afc_track_info *out);
enum gsm_l1_temp {
	GSM_L1_TEMP_OK,
	GSM_L1_TEMP_NOT_READ,     /* no reading yet */
	GSM_L1_TEMP_NO_CAL,       /* EELITE 67 has no usable type 3 entry */
	GSM_L1_TEMP_NO_TABLE,     /* no NTC table (stock region or, in a RAM boot, the stock firmware) */
	GSM_L1_TEMP_BAD_THRESH,   /* EELITE 15 missing or refused (the transmit calibration) */
	GSM_L1_TEMP_ADC,          /* the conversion failed */
};
const char *gsm_l1_temp_name(uint8_t status);
void gsm_l1_rx_info(struct gsm_l1_rx_info *out);
/*
 * The platform's deep sleep (FW89's SCCU sleep, D86). Camped in idle mode with the paging plan
 * (GSM_L1_CBCH_REQ's paging_update), layer 1 reads its own paging block only (DRX: TS 45.002
 * 6.5.3, the block two paging blocks on with extended paging, every block with paging
 * reorganisation) and a BCCH block every 30 s (TS 45.008 6.6.1), measuring in the frames right
 * after each block; the frames between carry empty windows. After a sleep it publishes an empty
 * window, then the RF init, then the block's first receive, as the stock does
 * (doc/hw/clocks.md fact 39). Without a job (between two searches, no SIM) the receiver and the DSP
 * are off and only a request ends the rest. IRQ masked, from the idle thread:
 * gsm_l1_sleep_frames(): how many frame interrupts, from the next one on, may go by without
 * layer 1 (the empty window it published last runs in the next frame); 0 when not now.
 * gsm_l1_slept(): right after the sleep, the frame interrupts that went by.
 */
uint32_t gsm_l1_sleep_frames(void);
void gsm_l1_slept(uint32_t frames);
struct gsm_l1_sleep_info {
	bool drx;          /* reading the own paging block only */
	bool plan;         /* the paging plan is there and matches the cell's SI3 */
	uint8_t page_mode; /* 0 normal, 1 extended, 2 reorganisation */
	uint8_t period;    /* BS_PA_MFRMS of the plan, 0: no plan */
	uint8_t si3_period; /* BS_PA_MFRMS of the SI3 layer 1 read, 0: none yet */
	uint16_t block;    /* the own paging block: multiframe * blocks + CCCH block */
	uint32_t blocks;   /* paging blocks DRX read */
	uint32_t decoded;  /* own paging blocks decoded with a good CRC (DRX or not) */
	uint32_t crc_bad;  /* own paging blocks decoded with a bad CRC */
	uint32_t lost;     /* own paging blocks without a result from the DSP */
	uint32_t bcch;     /* BCCH blocks DRX read */
	uint32_t sleeps;   /* gsm_l1_slept() calls */
	uint32_t frames;   /* the frames they slept */
	uint32_t early[2]; /* DRX blocks the DSP decoded from their first burst, from their first two */
	uint32_t rounds;   /* wake-ups that measured the neighbours */
	uint32_t rf_off;   /* times the receiver was switched off */
	uint32_t rf_off_frames; /* the frames it was off */
};
void gsm_l1_sleep_info(struct gsm_l1_sleep_info *out);

/* Timing violations since the last radio start. Safe while the radio is off. */
void gsm_l1_late_counts(uint32_t *frame, uint32_t *mid, uint32_t *commit);
/* Both readings are zero until the first late INT1. */
void gsm_l1_first_late_mid(uint16_t *tick, uint16_t *scheduled);

/*
 * The packet channel's counters, for diagnostics: blocks armed and read, late interrupts taken,
 * blocks transmitted, RTS_INDs and PDCH_UL_REQs; the last block's frame number and the DSP's
 * status word as the layer saw it. Then the camp's (l1_camp.c): the cell's blocks commanded,
 * not commanded (the pipe busy), read and given up, and the access bursts sent, with how many
 * of them fell in a frame where a cell block starts (that block is left to the air). Any
 * context, not atomically.
 */
struct gsm_l1_pdch_trace {
	uint32_t armed, read, lost, tx, rts, ul_req; /* armed: PDCH commands; lost: blocks the DSP
	                                             * flagged */
	uint32_t arm_busy, arm_setup, arm_refused, rejected; /* arm_busy: unused; a command waiting
	                                                     * for the pipe, refused by it; rejected
	                                                     * by the DSP */
	uint32_t tx_late, tx_full;  /* a PDCH_UL_REQ past its block's record (data goes at a later
	                            * block, a control block is dropped), or dropped with the channel
	                            * off or no free slot */
	uint32_t tx_preempted;     /* data blocks put back for a control block (repeated on the nack) */
	uint32_t tx_control;       /* control blocks sent */
	uint32_t tx_staged;        /* data records submitted for DSP selection, retries included */
	uint32_t tx_dummy;         /* Packet Uplink Dummy Control Blocks not taken (the network skips them) */
	uint32_t tx_busy_fn;       /* unused (the CCH_TX scheme's) */
	uint32_t tx_busy, tx_fail; /* unused (the CCH_TX scheme's) */
	uint32_t last_fn;
	uint32_t read_offset; /* frames after the block's first burst that its record was read */
	uint8_t uplink;       /* the layer believes an uplink TBF runs (RTS_INDs wanted) */
	uint32_t rach_fn;     /* the frame the last RACH went out in (the numbering the cell sees) */
	unsigned int last_status;
	uint32_t cell_armed, cell_refused, cell_read, cell_lost;
	uint32_t rach_sent, rach_on_rx, rach_blocked; /* scheduled, overlapping RX, denied TX window */
	uint32_t ptcch_tx, ptcch_ta; /* the PTCCH's bursts sent, and advances received */
};
void gsm_l1_pdch_trace(struct gsm_l1_pdch_trace *out);

/* The traffic channel's counters, for diagnostics: FACCH and SACCH blocks sent and received, the
 * received ones the DSP flagged, the first frame of the last channel and its timing advance. */
struct gsm_l1_tch_trace {
	uint32_t facch_tx, facch_rx, sacch_tx, sacch_rx, bad;
	uint32_t first_bad, last_bad, periods;
	uint16_t first_errors;
	uint8_t last_quality;
	uint32_t fn;
	uint8_t tn, ta;
	uint32_t dtx; /* bursts of silence left out */
	uint32_t sacch_missing, sacch_crc; /* no DSP result, or a result with a bad checksum */
};
/* Latest complete TCH/F period, full quality in bits 3:0 and subset in 7:4.
 * Returns -1 until a period completes or after release. */
int gsm_l1_tch_quality(void);
/* RXLEV of the same period, full in bits 5:0 and subset in 13:8, from the calibrated levels of its
 * bursts. -1 without a period, and on a phone without the gain calibration. */
int gsm_l1_tch_rxlev(void);
/* What the packet channel's reports to the network carry (TS 45.008 10.2.3), coded as in TS 44.060
 * 11.2.6. Reading it is the report: SIGN_VAR's mean starts anew. */
struct gsm_l1_pdch_quality {
	uint8_t c_value;
	uint8_t sign_var; /* 63: nothing measured yet, or the largest */
	uint8_t i_level[8]; /* per timeslot; 0xFF: not measured */
};
void gsm_l1_pdch_quality(struct gsm_l1_pdch_quality *q);
void gsm_l1_tch_trace(struct gsm_l1_tch_trace *out);

/*
 * The SIM: one command APDU (T=0 on the SIM line, platform/sim) and its answer. The card is
 * started at the first command; one that fails on the line stops it. A card that doesn't start or
 * stops answering gets 6F 00 (technical problem), so the caller's job ends with an error. Returns
 * the answer's length including SW1 SW2, or a negative errno (-EINVAL). Blocking; not to be called
 * from gsm_l1_work(). When GSM_L1_RECEIVE_ONLY only the commands that read are sent (SELECT,
 * STATUS, READ BINARY, READ RECORD, SEEK, GET RESPONSE, VERIFY CHV); any other is answered 98 04
 * (access condition not fulfilled) without reaching the card.
 */
int gsm_l1_sim(const uint8_t *apdu, size_t len, uint8_t *resp, size_t max);
