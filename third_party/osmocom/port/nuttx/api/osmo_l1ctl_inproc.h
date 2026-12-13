/* SPDX-License-Identifier: MIT */
/*
 * The layer-1 side of the in-process L1CTL transport (l1ctl_inproc.c), which replaces
 * layer23's Unix socket on FW89 (S8.3). Messages are whole L1CTL messages (struct l1ctl_hdr
 * first), without the socket transport's 16-bit length prefix.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* Called in layer23's thread for every message layer23 sends; the bytes are only valid during
 * the call. Returns 0 or a negative errno. */
typedef int (*osmo_l1ctl_sink_t)(void *data, const uint8_t *msg, size_t len);

void osmo_l1ctl_inproc_set_sink(osmo_l1ctl_sink_t sink, void *data);

/* Hands a message from layer 1 to layer23. Any thread may call it, but not an interrupt
 * handler. Returns 0, -EAGAIN when the queue is full or -ENOTCONN before layer23 opened the
 * transport. */
int osmo_l1ctl_inproc_rx(const uint8_t *msg, size_t len);

/* Tells layer23 the cell is lost (its S_L1CTL_LOSS_IND, raised in its thread before the messages
 * waiting): camped, it reselects; in a dedicated channel, the RR aborts it. For a layer 1 that was
 * stopped and started again (fw89 radio off/on). Returns 0 or -ENOTCONN. */
int osmo_l1ctl_inproc_loss(void);

/* Tells layer23 that the last channel request it sent was dropped by layer 1, not sent (a packet
 * access that a packet channel ended): the request's side stops waiting for its confirmation.
 * Queued behind the messages before it. Returns 0 or a negative errno as osmo_l1ctl_inproc_rx. */
int osmo_l1ctl_inproc_rach_dropped(void);

struct osmo_l1ctl_inproc_stats {
	uint32_t tx, tx_dropped, rx, rx_dropped;
};
void osmo_l1ctl_inproc_stats(struct osmo_l1ctl_inproc_stats *out);
