/* SPDX-License-Identifier: MIT */
#pragma once

/* The user's choice of a network (l23_network.c), on layer23's thread. */
void osmo_l23_network_init(void);
/* After each round of the app's loop: a chosen network that refused the phone. */
void osmo_l23_network_update(void);
