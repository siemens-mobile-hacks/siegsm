/* SPDX-License-Identifier: MIT */
/*
 * The mobile app's registration as a phone shows it (l23_status.c): services/telephony reads it
 * with osmo_l23_status() and publishes it on the bus. Plain data, so that service needs no
 * Osmocom header.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define L23_OPERATOR_MAX 17
#define L23_NAME_MAX 73 /* 24 characters */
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
	char operator[L23_OPERATOR_MAX]; /* the network's name (l23_names.c), else its MCC-MNC, else "" */
	char msisdn[L23_MISDN_MAX]; /* the SIM's own number (EF-MSISDN): "+" or "0" and the digits; "" when
	                             * the SIM has none or it is not read yet */
	uint8_t update;             /* enum l23_update */
	char name[L23_NAME_MAX];     /* operator, whole: the full name up to 18 characters, else the short one
	                              * if there is one */
	char provider[L23_NAME_MAX]; /* while registered: the SIM's service provider, when the SIM wants it
	                              * below the network's name, or the network isn't its own; else "" */
};

/* The registration now, read from the app's state (which races the app's thread: fine for a
 * few bytes that are only displayed). The signal is the camped cell's: while a connection is set
 * up (a location update) and while the cell is synced again after it, the level last measured
 * on that cell, not 0. Returns 0, or -ENOTCONN when no app runs. */
int osmo_l23_status(struct l23_status *out);

/*
 * Called on the app's thread after each turn of its loop (a message from layer 1, a timer, a
 * request from the phone): the state above may have changed. A reader waits for this instead of
 * polling (services/telephony). The hook must not block. NULL: none.
 */
void osmo_l23_set_loop_hook(void (*hook)(void));

/* The packet side's attach (the modem app's state). */
enum l23_gmm {
	L23_GMM_NONE = 0, /* no app */
	L23_GMM_IDLE,     /* not attached */
	L23_GMM_ATTACHING,
	L23_GMM_ATTACHED,
};

/*
 * What the stack is doing, for services/telephony's state line and the events it logs
 * (l23_state.c, firmware only). The flags are levels the service watches for edges at its poll;
 * the attach failures are counted as they come (the modem app's GMM callback).
 */
struct l23_state {
	char mm[48];          /* the MM state's name, e.g. "MM IDLE" */
	char mm_idle[48];     /* MM IDLE's substate, e.g. "attempting to update"; "" in other states */
	uint8_t gmm;          /* enum l23_gmm */
	int16_t arfcn;        /* the cell camped on, -1 when none */
	int16_t rxlev_dbm;    /* its level, -128 not measured (also while a connection is set up) */
	char plmn[8];         /* its MCC-MNC, "" when none */
	uint8_t lu_attempts;  /* the location update's attempt counter */
	uint8_t lu_cause;     /* the network's last reject cause, 0 when none */
	bool lu_waiting;      /* T3211 runs: an update ended without one and waits to try again */
	bool limited;         /* the network rejected the update: limited service */
	bool no_cell;         /* the search ended with no cell to camp on */
	bool searching;       /* looking for a network after a camp was lost */
	uint32_t attach_failures; /* GPRS attaches that ended without one, since the start */
	uint8_t attach_cause;     /* the last one's GMM cause */
};

/* 0, or -ENOTCONN when no app runs. */
int osmo_l23_state(struct l23_state *out);
