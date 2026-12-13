/* SPDX-License-Identifier: MIT */
/* struct tcphdr with Linux's field names, as libosmo-gprs's slhc.c uses them (RFC 793 layout,
 * little-endian bit order: ARM9 runs little-endian). */
#pragma once
#include <stdint.h>

struct tcphdr {
	uint16_t source;
	uint16_t dest;
	uint32_t seq;
	uint32_t ack_seq;
	uint16_t res1 : 4, doff : 4, fin : 1, syn : 1, rst : 1, psh : 1, ack : 1, urg : 1, ece : 1,
		cwr : 1;
	uint16_t window;
	uint16_t check;
	uint16_t urg_ptr;
};
