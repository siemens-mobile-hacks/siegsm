/* SPDX-License-Identifier: MIT */
/*
 * osmo_l23_sim_look(): reads the card's files for a diagnostics screen. platform/sim keeps what
 * passes (siegsm/sim_info.h), so the answers are only waited for here. One file or record is one job
 * in the queue that everyone's SIM jobs share, asked for when the one before is answered: another
 * user waits for one of them at most. While the phone registers or has a connection the next
 * job waits, and a call ends it.
 */
#include <errno.h>
#include <stdatomic.h>
#include <string.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/sim.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/timer.h>

#include <siegsm/l23/osmo_l23_call.h>
#include <siegsm/l23/osmo_l23_sim.h>
#include <siegsm/sim_info.h>

#include "l23_files.h"

#define WAIT_MS  500
#define WAITS    120 /* a minute */

#define NO_LIST  0xff

/* open: also while the card waits for its PIN. service: of EF-SST, 0 for none. list: enum
 * sim_list, whose records are all read; others that have records give their first. */
static const struct {
	uint16_t dir, file;
	uint8_t service, list;
	bool open, records;
	uint8_t item; /* enum sim_item + 1 */
} FILES[] = {
	{0, 0x2fe2, 0, NO_LIST, true, false, SIM_ITEM_ICCID + 1},
	{0, 0x2f00, 0, NO_LIST, true, true, 0},
	{DF_GSM, 0x6fae, 0, NO_LIST, true, false, SIM_ITEM_PHASE + 1},
	{DF_GSM, 0x6f05, 0, NO_LIST, true, false, SIM_ITEM_LANGUAGES + 1},
	{DF_GSM, 0x6fad, 0, NO_LIST, true, false, SIM_ITEM_ADMIN + 1},
	{DF_GSM, 0x6f38, 0, NO_LIST, false, false, SIM_ITEM_SERVICES + 1},
	{DF_GSM, 0x6f46, 17, NO_LIST, true, false, SIM_ITEM_OPERATOR + 1},
	{DF_GSM, 0x6f07, 0, NO_LIST, false, false, SIM_ITEM_IMSI + 1},
	{DF_GSM, 0x6f7e, 0, NO_LIST, false, false, SIM_ITEM_LOCATION + 1},
	{DF_GSM, 0x6f53, 38, NO_LIST, false, false, SIM_ITEM_ROUTING + 1},
	{DF_GSM, 0x6f30, 7, NO_LIST, false, false, SIM_ITEM_PREFERRED + 1},
	{DF_GSM, 0x6f60, 43, NO_LIST, false, false, SIM_ITEM_PREFERRED_ACT + 1},
	{DF_GSM, 0x6f7b, 0, NO_LIST, false, false, SIM_ITEM_FORBIDDEN + 1},
	{DF_GSM, 0x6f31, 0, NO_LIST, false, false, SIM_ITEM_SEARCH + 1},
	{DF_TELECOM, 0x6f4d, 31, NO_LIST, false, true, 0},
	{DF_TELECOM, 0x6f3c, 4, SIM_LIST_SMS, false, true, 0},
	{DF_TELECOM, 0x6f40, 9, SIM_LIST_OWN, false, true, 0},
	{DF_TELECOM, 0x6f49, 18, SIM_LIST_SERVICE, false, true, 0},
	{DF_TELECOM, 0x6f44, 13, SIM_LIST_DIALLED, false, true, 0},
	{DF_TELECOM, 0x6f3b, 3, SIM_LIST_FIXED, false, true, 0},
	{DF_TELECOM, 0x6f3a, 2, SIM_LIST_CONTACTS, false, true, 0},
};
#define FILES_N (sizeof(FILES) / sizeof(FILES[0]))

static atomic_bool looking;
/* layer23's thread only */
static struct osmocom_ms *of;
static uint32_t handle;
static unsigned at, record, waits;
static bool everything;
static struct sim_info card;
static struct osmo_timer_list timer;

static void next(void);

static void end(void) {
	osmo_timer_del(&timer);
	of = NULL;
	looking = false;
}

/* Read before, by whomever, or known not to be there. */
static bool known(void) {
	const struct sim_list_use *l = FILES[at].list != NO_LIST ? &card.lists[FILES[at].list] : NULL;
	unsigned item = FILES[at].item;

	if (l)
		return l->absent || (l->places && l->read >= l->places);
	if (item--)
		return card.have[item] || (card.missing[item / 8] >> item % 8 & 1);
	return (FILES[at].file == 0x2f00 ? card.usim : card.barred_valid) >= 0;
}

static bool wanted(void) {
	unsigned s = FILES[at].service;

	if (!everything && known())
		return false;
	if (!FILES[at].open && !card.pin_open)
		return false;
	/* A table that isn't known forbids nothing: the card says itself what it has. */
	return !s || (s - 1) / 4 >= card.have[SIM_ITEM_SERVICES] ||
	       (card.services[(s - 1) / 4] >> (s - 1) % 4 * 2 & 3) == 3;
}

static void reply(struct osmocom_ms *ms, struct msgb *msg) {
	const struct sim_hdr *sh = (const struct sim_hdr *)msg->data;
	bool ok = sh->job_type == SIM_JOB_OK, mine = of == ms && sh->handle == (int)handle;

	sim_close(ms, sh->handle);
	msgb_free(msg);
	if (!mine) /* of a reading that was ended */
		return;
	handle = 0;
	sim_info(&card);
	if (!card.up) {
		end();
		return;
	}
	if (ok && FILES[at].list != NO_LIST && record < card.lists[FILES[at].list].places) {
		record++;
	} else {
		at++;
		record = 1;
	}
	next();
}

static void again(void *unused) {
	(void)unused;
	next();
}

static void next(void) {
	struct l23_call call;
	int mm = of->mmlayer.state;

	if (!of->started || (osmo_l23_call_status(&call) == 0 && call.state != L23_CALL_NONE &&
	                     call.state != L23_CALL_ENDED)) {
		end();
		return;
	}
	if (mm != GSM48_MM_ST_NULL && mm != GSM48_MM_ST_MM_IDLE) {
		if (++waits > WAITS)
			end();
		else
			osmo_timer_schedule(&timer, 0, WAIT_MS * 1000);
		return;
	}
	waits = 0;
	while (at < FILES_N && !wanted())
		at++;
	if (at == FILES_N) {
		end();
		return;
	}
	handle = sim_open(of, reply);
	struct msgb *msg = handle ? gsm_sim_msgb_alloc(handle,
	        FILES[at].records ? SIM_JOB_READ_RECORD : SIM_JOB_READ_BINARY) : NULL;
	if (!msg) {
		if (handle)
			sim_close(of, handle);
		end();
		return;
	}
	struct sim_hdr *sh = (struct sim_hdr *)msg->data;
	sh->path[0] = FILES[at].dir;
	sh->path[1] = 0;
	sh->file = FILES[at].file;
	sh->rec_no = record;
	sh->rec_mode = 4; /* absolute */
	sim_job(of, msg);
}

void l23_look_stop(void) {
	end();
	handle = 0;
}

void l23_look_run(struct osmocom_ms *ms, bool all) {
	if (!ms) {
		l23_look_stop();
		return;
	}
	if (of)
		return;
	osmo_timer_setup(&timer, again, NULL);
	of = ms;
	at = waits = 0;
	everything = all;
	record = 1;
	looking = true;
	sim_info(&card);
	next();
}

bool osmo_l23_sim_looking(void) {
	return looking;
}

void l23_look_queued(void) {
	looking = true;
}
