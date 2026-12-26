/* SPDX-License-Identifier: MIT */
/*
 * SieGSM, the GSM/GPRS stack for Siemens SGOLD2 phones: its version, its start-up configuration
 * and all of its public headers (doc/api.md). What the host firmware implements for it is in
 * the headers of <siegsm/port/>.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <siegsm/cbch.h>
#include <siegsm/gsm_l1.h>
#include <siegsm/l1.h>
#include <siegsm/l23/osmo_exit.h>
#include <siegsm/l23/osmo_l1ctl_inproc.h>
#include <siegsm/l23/osmo_l23_call.h>
#include <siegsm/l23/osmo_l23_cell.h>
#include <siegsm/l23/osmo_l23_pdp.h>
#include <siegsm/l23/osmo_l23_sim.h>
#include <siegsm/l23/osmo_l23_sms.h>
#include <siegsm/l23/osmo_l23_status.h>
#include <siegsm/l23/osmo_l23_time.h>
#include <siegsm/l23/osmo_l23_ussd.h>
#include <siegsm/l23/osmo_mem.h>
#include <siegsm/sim.h>
#include <siegsm/sms.h>
#include <siegsm/stk.h>
#include <siegsm/ussd.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The API's version (CHANGELOG.md): a different major is incompatible, a higher minor adds. */
#define SIEGSM_API_VERSION_MAJOR 1
#define SIEGSM_API_VERSION_MINOR 0
#define SIEGSM_API_VERSION_PATCH 0
#define SIEGSM_API_VERSION_OF(major, minor, patch) \
	(((uint32_t)(major) << 16) | ((uint32_t)(minor) << 8) | (uint32_t)(patch))
#define SIEGSM_API_VERSION SIEGSM_API_VERSION_OF(SIEGSM_API_VERSION_MAJOR, \
	SIEGSM_API_VERSION_MINOR, SIEGSM_API_VERSION_PATCH)

/* The version the library was built as, SIEGSM_API_VERSION's value there. */
uint32_t siegsm_version(void);

enum siegsm_pin_result {
	SIEGSM_PIN_OK,
	SIEGSM_PIN_WRONG,
	SIEGSM_PIN_BLOCKED,
	SIEGSM_PIN_ERROR, /* no verdict: the card did not answer or refused the command; it may have
	                   * counted a try all the same */
};

/*
 * The application's events. Each may be NULL. radio runs on the layer 1 worker, the others on the
 * layer23 thread; they must not block (forward them to the application's own queue or bus).
 */
struct siegsm_config {
	uint32_t api_version; /* SIEGSM_API_VERSION as the caller was built */
	void *ctx;            /* passed to every callback */
	/* Layer 1 was switched on (registration starts again) or off (no service). */
	void (*radio)(void *ctx, bool on);
	/* The SIM answered a PIN verification; tries left after a wrong one or
	 * an error, 0 unknown. */
	void (*pin_result)(void *ctx, enum siegsm_pin_result result, uint8_t tries);
	/* The SIM answered osmo_l23_sim_unblock(): OK, the PIN is the new one; WRONG, the PUK was,
	 * tries left (0 unknown), as for ERROR; BLOCKED, no PUK try is left and the SIM is unusable for good. */
	void (*puk_result)(void *ctx, enum siegsm_pin_result result, uint8_t tries);
	/* The network told its time, its zone or both; t is valid during the call. */
	void (*network_time)(void *ctx, const struct siegsm_network_time *t);
	/* The SIM answered osmo_l23_sim_code(), once for each accepted one: tries left of the code it
	 * asked for (PIN, PIN2 or PUK2) after a wrong one or an error, 0 unknown. BLOCKED: none left.
	 * For the PIN the SIM then asks for its PUK as at a start. */
	void (*code_result)(void *ctx, enum l23_sim_code code, enum siegsm_pin_result result,
	        uint8_t tries);
	/* SIM Toolkit: siegsm_stk_run() has something to do (siegsm/stk.h). Also from the layer 1
	 * worker. NULL: the card isn't told that there is a Toolkit. */
	void (*toolkit)(void *ctx);
};

/*
 * Before anything else: keeps cfg's callbacks (the struct is copied). 0, or -EINVAL when cfg
 * is NULL or was built for another major version.
 */
int siegsm_init(const struct siegsm_config *cfg);

#ifdef __cplusplus
}
#endif
