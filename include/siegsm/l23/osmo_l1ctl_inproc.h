/* SPDX-License-Identifier: MIT */
/*
 * The layer-1 side of the in-process L1CTL transport (l1ctl_inproc.c), which replaces
 * layer23's Unix socket in a firmware. Messages are whole L1CTL messages (struct l1ctl_hdr
 * first), without the socket transport's 16-bit length prefix.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Called in layer23's thread for every message layer23 sends; the bytes are only valid during
 * the call. Returns 0 or a negative errno. */
typedef int (*osmo_l1ctl_sink_t)(void *data, const uint8_t *msg, size_t len);

/* Configure the EELITE 299 monitor bands before layer2_open. */
void osmo_l1ctl_inproc_set_bands(uint16_t mask);
/* The firmware's version for the IMEISV, a digit each, before layer2_open(); 0.0 without.
 * -EINVAL: more than a digit, or 9.9, which TS 23.003 reserves. */
int osmo_l1ctl_inproc_set_software_version(unsigned major, unsigned minor);
void osmo_l1ctl_inproc_set_sink(osmo_l1ctl_sink_t sink, void *data);

/* Private UL_TBF_CFG extension after the standard request. */
struct osmocom_ms;
struct osmo_l1ctl_usf {
	uint8_t slot[8]; /* 0xff for a single-block allocation */
};
int osmo_l1ctl_inproc_ul_tbf(struct osmocom_ms *ms, uint8_t ref, uint8_t mask,
        uint32_t start_fn, const uint8_t usf[8]);

/* The packet channel's timing advance (0..63) and highest power (MS_TXPWR_MAX_CCH as a power control
 * level), its access bursts' too: an L1CTL_PARAM_REQ on RSL_CHAN_OSMO_PDCH. Both have a value that
 * keeps the last order; with INPROC_TA_NONE the channel sends access bursts alone until an advance
 * comes. A power order starts an access: it forgets the last assignment's alpha and gammas. */
#define INPROC_TA_KEEP    0x7Fu
#define INPROC_TA_NONE    0xFFu
#define INPROC_POWER_KEEP 0xFFu
int osmo_l1ctl_inproc_pdch_param(struct osmocom_ms *ms, uint8_t ta, uint8_t tx_power);

/* The packet channel's power parameters (TS 45.008 10.2.1), after such a request that keeps both:
 * the fields as the network codes them, INPROC_POWER_KEEP for an alpha or a gamma not given; with
 * cell_alpha INPROC_POWER_KEEP the rest of the cell's stay as they are too. */
struct osmo_l1ctl_packet_power {
	uint8_t alpha;    /* the assignment's, in tenths */
	uint8_t gamma[8]; /* per timeslot, 2 dB steps */
	uint8_t cell_alpha, t_avg_w, t_avg_t, pb, pc_meas_chan, n_avg_i;
};
/* The continuous timing advance (PTCCH), after such a request too: the timing advance index, or
 * INPROC_TAI_NONE, its timeslot, and whether the cell's access bursts have 11 bits. */
#define INPROC_TAI_NONE 0xFFu
struct osmo_l1ctl_packet_ptcch {
	uint8_t index, tn, wide;
};
/* The frame from which the advances, indexes and powers ordered after this hold (UINT32_MAX: at once),
 * after such a request too. */
int osmo_l1ctl_inproc_packet_param_start(struct osmocom_ms *ms, uint32_t start_fn);
/* A packet assignment received on the channel, after such a request too: the TBF configuration with
 * its start_fn brings the carriers. */
struct osmo_l1ctl_packet_assignment {
	uint32_t start_fn;
	/* Every TBF gets its timeslots anew. Otherwise the other direction's goes on, and with
	 * carriers or a training sequence that are not the channel's the answer is -EBUSY. */
	uint8_t moves;
	uint8_t has_carriers;
	uint8_t hopping, tsc, hsn, maio, n;
	uint16_t ma[64]; /* layer23's ARFCNs, ma[0] without hopping */
};
int osmo_l1ctl_inproc_packet_assignment(struct osmocom_ms *ms, const struct osmo_l1ctl_packet_assignment *a);
int osmo_l1ctl_inproc_packet_ptcch(struct osmocom_ms *ms, const struct osmo_l1ctl_packet_ptcch *ptcch);
int osmo_l1ctl_inproc_packet_power(struct osmocom_ms *ms, const struct osmo_l1ctl_packet_power *power);

/* Derived schedule only. A zero period withdraws permission to use an
 * unreserved CCCH block. The callback runs on the Layer23 thread. */
struct osmo_l1ctl_paging {
	uint16_t arfcn, protected_mf;
	/* The own paging block, and the one extended paging adds: CCCH block numbers over the paging
	   period, multiframe * blocks + block (l23_paging.h). */
	uint16_t block, extended;
	uint8_t period, combined;
};
typedef int (*osmo_l1ctl_paging_sink_t)(const struct osmo_l1ctl_paging *p);
void osmo_l1ctl_inproc_set_paging_sink(osmo_l1ctl_paging_sink_t sink);

/* Hands a message from layer 1 to layer23. Any thread may call it, but not an interrupt
 * handler. Returns 0, -EAGAIN when the queue is full or -ENOTCONN before layer23 opened the
 * transport. */
int osmo_l1ctl_inproc_rx(const uint8_t *msg, size_t len);

/* Tells layer23 the cell is lost (its S_L1CTL_LOSS_IND, raised in its thread before the messages
 * waiting): camped, it reselects; in a dedicated channel, the RR aborts it. For a layer 1 that was
 * stopped and started again (radio off/on). Returns 0 or -ENOTCONN. */
int osmo_l1ctl_inproc_loss(void);

/* Ring-private TRAFFIC_IND carrying only the reporting channel number. */
#define INPROC_TCH_PERIOD 0x20u
void gsm48_rr_tch_period(struct osmocom_ms *ms, uint8_t chan_nr);

/* Ring-private carrier result. A hit still needs real SCH and BCCH. */
#define INPROC_IDLE_NEIGHBOUR 0x40u
struct osmo_l1ctl_probe_result {
	uint32_t token;
	int32_t carrier; /* 1 detected, 0 absent, -1 interrupted */
};
typedef int (*osmo_probe_sink_t)(uint16_t serving, uint16_t target, uint32_t token);
void osmo_l1ctl_inproc_set_probe_sink(osmo_probe_sink_t callback);

/* A handover to another cell: GSM_L1_HANDOVER_REQ's steps, with layer23's ARFCNs. The callback runs
 * on the Layer23 thread. Negative errno: layer 1 didn't take the step. */
struct osmo_l1ctl_handover {
	uint8_t step; /* enum gsm_l1_handover_step */
	uint16_t arfcn;
	uint8_t bsic;
	uint16_t timeout_frames;
	uint8_t reference;
	bool until_advance;
	uint8_t timing_advance;
};
typedef int (*osmo_l1ctl_handover_sink_t)(const struct osmo_l1ctl_handover *req);
void osmo_l1ctl_inproc_set_handover_sink(osmo_l1ctl_handover_sink_t sink);
int osmo_l1ctl_handover(const struct osmo_l1ctl_handover *req);

/* Ring-private GSM_L1_HANDOVER_IND, on an FBSB_CONF. */
#define INPROC_HANDOVER 0x20u
struct osmo_l1ctl_handover_ind {
	uint32_t fn, frames;
	uint16_t ticks;
	uint8_t event; /* enum gsm_l1_handover_event */
};
void gsm48_rr_handover_ind(struct osmocom_ms *ms, const struct osmo_l1ctl_handover_ind *ind);

/* Ring-private GSM_L1_NEIGH_ID_IND, on an FBSB_CONF. */
#define INPROC_NEIGHBOUR_ID 0x10u
struct osmo_l1ctl_neighbour_id {
	uint16_t arfcn;
	uint8_t bsic; /* GSM_L1_BSIC_NONE: not found */
};
void gsm322_neighbour_id(struct osmocom_ms *ms, uint16_t arfcn, uint8_t bsic);

/* Ring-private RACH_CONF flag, transferred to msgb metadata before LAPDm. */
#define INPROC_PACKET_RACH 0x80u
#define INPROC_RACH_CB 4

struct osmo_l1ctl_inproc_stats {
	uint32_t tx, tx_dropped, rx, rx_dropped;
	uint32_t shed; /* data blocks dropped while the stack's memory was short (osmo_mem_shed()) */
};
void osmo_l1ctl_inproc_stats(struct osmo_l1ctl_inproc_stats *out);
