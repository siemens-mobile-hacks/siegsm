/* SPDX-License-Identifier: MIT */
/*
 * The packet channel's uplink power (TS 45.008 10.2.1, doc/hw/gsm-l1-calibration.md): the level from
 * alpha, gamma and the filtered receive level C, never above MS_TXPWR_MAX_CCH. Pure, for the host
 * tests; l1_txpower.c holds the state.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <siegsm/gsm_l1.h>

struct l1_pktpwr {
	uint8_t alpha;    /* the assignment's, or GSM_L1_PDCH_POWER_KEEP: the cell's */
	uint8_t gamma[8]; /* GSM_L1_PDCH_POWER_KEEP: none, counts as 0 */
	uint8_t cell_alpha, t_avg_w, t_avg_t, pb, pc_meas_chan, n_avg_i;
	int32_t c;        /* C in -dBm x 8, 16 fraction bits */
	uint32_t samples;
	bool skip;        /* a BCCH carrier's block between two samples */
};

/* No parameters and no level: the level stays MS_TXPWR_MAX_CCH's. */
void l1_pktpwr_reset(struct l1_pktpwr *p);
/* A new access or assignment: the last one's alpha and gammas are gone, C goes on. */
void l1_pktpwr_new(struct l1_pktpwr *p);
void l1_pktpwr_orders(struct l1_pktpwr *p, const struct gsm_l1_pdch_power *o);
/* Another cell: its level starts anew. */
void l1_pktpwr_forget_level(struct l1_pktpwr *p);
/* The serving cell's paging block, one per paging period of n 51-multiframes: -dBm x 8. */
void l1_pktpwr_idle(struct l1_pktpwr *p, uint16_t power_x8, uint8_t n);
/* A block of the packet channel: the mean of its four bursts. Bursts off the BCCH carrier come
 * corrected by l1_pktpwr_pb(); they count only where the cell says so (PC_MEAS_CHAN 1). */
void l1_pktpwr_block(struct l1_pktpwr *p, uint16_t power_x8);
uint16_t l1_pktpwr_pb(const struct l1_pktpwr *p, uint16_t power_x8);
/* The power control level on timeslot tn, for MS_TXPWR_MAX_CCH's level max_cch. */
uint8_t l1_pktpwr_pcl(const struct l1_pktpwr *p, uint8_t band, uint8_t tn, uint8_t max_cch);
