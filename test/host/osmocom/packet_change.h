/* SPDX-License-Identifier: MIT */
/* test_packet_change.c's parts: the network and layer 1 (packet_change_l1.c), the port's hooks
 * (packet_change_port.c). The parts' private headers don't go together in one file. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#include <siegsm/gsm_l1.h>

/* A channel of the network: cyclic hopping (HSN 0) over n carriers, in ascending order. */
struct air_channel {
	uint8_t tn, tsc, maio, n;
	uint16_t arfcn[4];
};

/* A block that the phone sent, as the air has it. */
struct air_block {
	uint32_t fn;
	const struct air_channel *channel;
	uint8_t len, block[23];
};

extern struct air_block air_sent[256];
extern unsigned air_sent_n;
extern unsigned air_missed; /* downlink blocks that the phone was not there for */

/* The network's block at fn on a channel; the uplink block after it is the USF's. */
void air_send(const struct air_channel *channel, uint32_t fn, const uint8_t block[23]);
void air_channels(const struct air_channel *first, const struct air_channel *second);
void air_start(uint32_t fn);
uint32_t air_frame(void); /* the next one; returns its number */
bool air_indication(struct gsm_l1_msg *m);

struct osmocom_ms *packet_change_port(void);
