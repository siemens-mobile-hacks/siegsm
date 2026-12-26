/* SPDX-License-Identifier: MIT */
/* The user's access point in the activation of a PDP context (l23_apn.c), on layer23's thread. */
#pragma once

#include <stdbool.h>

#include <osmocom/bb/common/apn.h>

/* The name and the protocol options of the next activation. */
void osmo_l23_apn_apply(struct osmobb_apn *apn);
/* Ends every context that runs or is being activated. The network may be asked several times. */
void osmo_l23_apn_end_contexts(void);
/* A context waits for the network's answer to its end: SM takes no other one yet. */
bool osmo_l23_apn_ending(void);
void osmo_l23_apn_init(void);
