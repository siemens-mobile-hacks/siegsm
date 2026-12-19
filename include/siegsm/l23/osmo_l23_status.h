/* SPDX-License-Identifier: MIT */
/*
 * The mobile app's registration as a phone shows it (l23_status.c): services/telephony reads it
 * with osmo_l23_status() and publishes it on the bus. Plain data, so that service needs no
 * Osmocom header.
 */
#pragma once

#include <stdint.h>

#define L23_OPERATOR_MAX 17
#define L23_MISDN_MAX 31 /* EF-MSISDN's number as osmocom-bb's subscriber keeps it */

enum l23_registration {
	L23_OFF = 0,      /* no usable SIM, or the app is not running */
	L23_SEARCHING,    /* looking for a network */
	L23_UNREGISTERED, /* a cell, but no registration (limited service, or registering) */
	L23_REGISTERED,   /* registered on the home network */
	L23_ROAMING,      /* registered on another network */
	L23_PIN_REQUIRED, /* the SIM asks for its PIN before anything else */
};

/* While L23_UNREGISTERED: how the registration on the camped cell goes. */
enum l23_update {
	L23_UPDATE_NONE = 0, /* not camped without a registration */
	L23_UPDATE_PENDING,  /* registering: no location update has failed yet */
	L23_UPDATE_FAILED,   /* a location update failed or was rejected: limited service */
};

struct l23_status {
	uint8_t registration; /* enum l23_registration */
	uint8_t signal;       /* 0 (nothing) to 4 (excellent): the bars, from the serving cell's level */
	char operator[L23_OPERATOR_MAX]; /* the network's name as it sent it, else its MCC-MNC, else "" */
	char msisdn[L23_MISDN_MAX]; /* the SIM's own number (EF-MSISDN): "+" or "0" and the digits; "" when
	                             * the SIM has none or it is not read yet */
	uint8_t update;             /* enum l23_update */
};

/* The registration now, read from the app's state (which races the app's thread: fine for a
 * few bytes that are only displayed). The signal is the camped cell's: while a connection is set
 * up (a location update) and while the cell is synced again after it, the level last measured
 * on that cell, not 0. Returns 0, or -ENOTCONN when no app runs. */
int osmo_l23_status(struct l23_status *out);
