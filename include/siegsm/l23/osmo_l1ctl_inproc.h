/* SPDX-License-Identifier: MIT */
/*
 * The layer-1 side of the in-process L1CTL transport (l1ctl_inproc.c), which replaces
 * layer23's Unix socket in a firmware. Messages are whole L1CTL messages (struct l1ctl_hdr
 * first), without the socket transport's 16-bit length prefix.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* Called in layer23's thread for every message layer23 sends; the bytes are only valid during
 * the call. Returns 0 or a negative errno. */
typedef int (*osmo_l1ctl_sink_t)(void *data, const uint8_t *msg, size_t len);

/* Configure the EELITE 299 monitor bands before layer2_open. */
void osmo_l1ctl_inproc_set_bands(uint16_t mask);
void osmo_l1ctl_inproc_set_sink(osmo_l1ctl_sink_t sink, void *data);

/* Private UL_TBF_CFG extension after the standard request. */
struct osmocom_ms;
struct osmo_l1ctl_usf {
	uint8_t slot[8]; /* 0xff for a single-block allocation */
};
int osmo_l1ctl_inproc_ul_tbf(struct osmocom_ms *ms, uint8_t ref, uint8_t mask,
        uint32_t start_fn, const uint8_t usf[8]);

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

/* Ring-private RACH_CONF flag, transferred to msgb metadata before LAPDm. */
#define INPROC_PACKET_RACH 0x80u
#define INPROC_RACH_CB 4

struct osmo_l1ctl_inproc_stats {
	uint32_t tx, tx_dropped, rx, rx_dropped;
	uint32_t shed; /* data blocks dropped while the stack's memory was short (osmo_mem_shed()) */
};
void osmo_l1ctl_inproc_stats(struct osmo_l1ctl_inproc_stats *out);
