/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The user's choice of a network (3GPP TS 23.122 4.4.3.1.2). A search makes a list, and a choice from it
 * keeps the phone on that network. Whatever doesn't lead to a registration leads back to the way the
 * network was chosen before: a search that found nothing, was cancelled or whose list nobody used, and a
 * network that isn't there or refuses the phone. A chosen network that refuses the phone later, or a
 * SIM without a last network at the start, leads to the automatic choice. During a call, also one that
 * waits for its re-establishment, a search and a choice are L23_NETWORK_BUSY, and every way back is
 * told at once and taken after the call.
 */
enum l23_network_state {
	L23_NETWORK_IDLE = 0,
	L23_NETWORK_SEARCHING,
	L23_NETWORK_LIST,      /* found some: osmo_l23_network_get(), for L23_NETWORK_LIST_S */
	L23_NETWORK_TRYING,    /* the chosen one */
	/* How the last request ended, until the next one */
	L23_NETWORK_CHOSEN,    /* registered on it */
	L23_NETWORK_NONE,      /* the search found nothing */
	L23_NETWORK_NOT_FOUND, /* the chosen one can't be reached */
	L23_NETWORK_REFUSED,   /* it does not accept the phone, also later */
	L23_NETWORK_BUSY,      /* a call, or a message that takes long, is on its way */
	L23_NETWORK_NO_SIM,
};

#define L23_NETWORK_LIST_S 180
#define L23_NETWORKS       24

struct l23_network {
	uint16_t mcc, mnc;
	bool three_digits;
	bool forbidden; /* it refused this SIM before */
	uint8_t signal; /* 0 to 4 */
	char name[73];  /* L23_NAME_MAX */
};

struct l23_network_choice {
	uint8_t state; /* enum l23_network_state */
	bool manual;
	uint8_t found;           /* networks in the list */
	struct l23_network last; /* the one that state is about, from L23_NETWORK_TRYING */
};

/* From any thread. 0 when the stack got it, -ENOTCONN before it runs; the callback tells the rest. */
int osmo_l23_network_search(void);
int osmo_l23_network_choose(uint16_t mcc, uint16_t mnc, bool three_digits);
int osmo_l23_network_automatic(void);
/* Ends a search, its list or a try. */
int osmo_l23_network_cancel(void);

void osmo_l23_network_choice(struct l23_network_choice *out);
/* 0, or -ENOENT past the end */
int osmo_l23_network_get(unsigned index, struct l23_network *out);
/* Runs on layer23's thread after every change of osmo_l23_network_choice(): not to block. */
void osmo_l23_network_callback(void (*changed)(void));

#ifdef __cplusplus
}
#endif
