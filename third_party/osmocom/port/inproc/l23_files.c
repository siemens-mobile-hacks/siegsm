/* SPDX-License-Identifier: MIT */
/*
 * Reads what subscriber.c doesn't: the card's phase and service table, then the files that these
 * announce (FW89's doc/hw/stock-sim.md, sections 2, 4 and 5). It starts once subscriber.c has read
 * the card, file after file in the queue that everyone's SIM jobs share, and again with each card.
 * As in the stock, a file that can't be read counts as one that isn't there, and the next one's turn
 * comes. FW89's own: what failed is read again a few times, and only that.
 */
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/sim.h>
#include <osmocom/bb/common/subscriber.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/signal.h>
#include <osmocom/core/timer.h>

#include <siegsm/l23/osmo_l23_sim.h>
#include <siegsm/l23/osmo_l23_sms.h>

#include "../../../../src/toolkit.h"
#include "l23_files.h"
#include "l23_names.h"

#define RETRY_S    10
#define RETRIES    5

/* EF-SMSS: byte 0 is the TP-MR used last. Read by any thread. */
static uint8_t smss[16];
static size_t smss_n;
static atomic_int sms_reference = -1;
static atomic_int sms_validity = 0xff;

static uint8_t services[32];
static size_t services_n;
static unsigned phase;

static struct {
	struct osmocom_ms *ms;
	uint32_t handle; /* a job is on its way */
	unsigned index, record, count;
	uint8_t sw1; /* of the last answer */
	bool valid;
	bool failed;   /* a record of this file */
	uint8_t why;   /* its sw1 */
	uint32_t done; /* a bit for each file that was read or isn't there */
	unsigned unread, retries;
	struct osmo_timer_list timer;
} at;

static void on_phase(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)record;
	(void)count;
	phase = n ? data[0] : 0;
	toolkit_card(phase >= 3);
}

static void on_services(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)record;
	(void)count;
	services_n = n < sizeof(services) ? n : sizeof(services);
	memcpy(services, data, services_n);
}

/* EL71 A0CEC0A8: without the table services 2, 4 and 7 are assumed. */
static void on_services_end(int result, bool valid) {
	(void)valid;
	if (result && !services_n) {
		services[0] = 0xcc;
		services[1] = 0x30;
		services_n = 2;
	}
}

bool l23_sim_service(unsigned service) {
	unsigned byte = (service - 1) / 4, shift = (service - 1) % 4 * 2;

	/* EL71 A0CEBF16: a phase 1 card has none of these, whatever its table says. */
	if (phase < 2 && (service == 3 || service == 5 || service >= 13))
		return false;
	return byte < services_n && (services[byte] >> shift & 3) == 3;
}

unsigned l23_sim_phase(void) {
	return phase;
}

static bool sms_service(void) {
	return l23_sim_service(4);
}

/* GSM 11.11 10.5.7. A longer file is written back only as far as it is known. */
static void on_smss(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)record;
	(void)count;
	if (n < 2)
		return;
	smss_n = n < sizeof(smss) ? n : sizeof(smss);
	memcpy(smss, data, smss_n);
	sms_reference = smss[0];
}

/* GSM 11.11 10.5.6: the last 28 bytes begin with what is present, 0 for yes, and end with TP-VP. */
static void on_smsp(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)record;
	(void)count;
	if (n >= 28 && n <= 80 && !(data[n - 28] & 0x10))
		sms_validity = data[n - 1];
}

int osmo_l23_sms_last_reference(void) {
	return sms_reference;
}

uint8_t osmo_l23_sms_validity(void) {
	return (uint8_t)sms_validity;
}

static void written(struct osmocom_ms *ms, struct msgb *msg) {
	sim_close(ms, ((const struct sim_hdr *)msg->data)->handle);
	msgb_free(msg);
}

void l23_sim_update(uint16_t dir, uint16_t file, uint8_t record, const uint8_t *data, size_t n) {
	struct osmocom_ms *ms = at.ms;
	if (!ms)
		return;
	uint32_t handle = sim_open(ms, written);
	struct msgb *msg = handle ? gsm_sim_msgb_alloc(handle,
	        record ? SIM_JOB_UPDATE_RECORD : SIM_JOB_UPDATE_BINARY) : NULL;
	if (!msg) {
		if (handle)
			sim_close(ms, handle);
		return;
	}
	struct sim_hdr *sh = (struct sim_hdr *)msg->data;
	sh->path[0] = dir;
	sh->path[1] = 0;
	sh->file = file;
	sh->rec_no = record;
	sh->rec_mode = 4; /* absolute */
	memcpy(msgb_put(msg, n), data, n);
	sim_job(ms, msg);
}

void l23_sms_reference_used(uint8_t reference) {
	if (sms_reference < 0 || smss[0] == reference)
		return;
	sms_reference = smss[0] = reference;
	l23_sim_update(DF_TELECOM, 0x6f43, 0, smss, smss_n);
}

static const struct l23_file files[] = {
	{DF_GSM, 0x6fae, false, 0, NULL, on_phase, NULL},
	{DF_GSM, 0x6f38, false, 0, NULL, on_services, on_services_end},
	/* EF-ADN: only its status is of interest. */
	{DF_TELECOM, 0x6f3a, true, 1, l23_fdn_wanted, NULL, l23_fdn_phonebook},
	{DF_TELECOM, 0x6f3b, true, 0, l23_fdn_on, l23_fdn_record, l23_fdn_records_end},
	{DF_TELECOM, 0x6f4b, true, 0, l23_fdn_extended, l23_fdn_extension, l23_fdn_extensions_end},
	{DF_TELECOM, 0x6f43, false, 0, sms_service, on_smss, NULL},
	{DF_TELECOM, 0x6f42, true, 1, NULL, on_smsp, NULL},
	{DF_GSM, 0x6fca, true, 1, NULL, l23_waiting_status, NULL},
	{DF_GSM, 0x6f11, false, 0, NULL, l23_waiting_cphs, l23_waiting_end},
	{DF_GSM, 0x6f46, false, 0, l23_names_wanted_spn, l23_names_spn, NULL},
	{DF_GSM, 0x6fc5, true, 10, l23_names_wanted_pnn, l23_names_pnn, NULL},
	{DF_GSM, 0x6fc6, true, 64, l23_names_wanted_opl, l23_names_opl, NULL},
	{DF_GSM, 0x6f14, false, 0, NULL, l23_names_cphs, NULL},
	{DF_GSM, 0x6f18, false, 0, NULL, l23_names_cphs_short, NULL},
	{DF_TELECOM, 0x6f3b, true, 0, l23_fdn_wanted_off, l23_fdn_record, l23_fdn_records_end},
	{DF_TELECOM, 0x6f4b, true, 0, l23_fdn_extended, l23_fdn_extension, l23_fdn_extensions_end},
};
#define FILES (sizeof(files) / sizeof(files[0]))
_Static_assert(FILES <= 32, "at.done");

static void next(void);

static void again(void *unused) {
	(void)unused;
	at.index = at.record = at.unread = 0;
	next();
}

void l23_files_again_fdn(void) {
	for (unsigned i = 0; i < FILES; i++)
		if (files[i].end == l23_fdn_phonebook || files[i].data == l23_fdn_record)
			at.done &= ~(1u << i);
	at.retries = 0;
	at.unread++;
	if (!at.handle && at.ms)
		osmo_timer_schedule(&at.timer, 0, 0);
}

/* After the last file of a round. */
static void round_end(void) {
	if (at.unread && at.retries < RETRIES) {
		at.retries++;
		osmo_timer_schedule(&at.timer, RETRY_S, 0);
	}
}

static void file_end(int result) {
	const struct l23_file *f = &files[at.index];

	at.record = 0;
	if (result == -EIO) {
		bool last = at.retries == RETRIES;
		at.unread++;
		if (!at.retries || last)
			printf("telephony: SIM file %04x not read (%02x)%s\n", f->file, at.why,
			        last ? ", given up" : "");
		if (!last)
			result = -EAGAIN;
	} else {
		at.done |= 1u << at.index;
	}
	if (f->end)
		f->end(result, at.valid);
	at.index++;
	next();
}

static bool more_records(void) {
	const struct l23_file *f = &files[at.index];

	return f->records && at.record < at.count && (!f->most || at.record < f->most);
}

static void reply(struct osmocom_ms *ms, struct msgb *msg) {
	const struct sim_hdr *sh = (const struct sim_hdr *)msg->data;
	const uint8_t *data = msg->data + sizeof(*sh);
	size_t n = msg->len > sizeof(*sh) ? msg->len - sizeof(*sh) : 0;
	const struct l23_file *f = &files[at.index];
	bool ok = sh->job_type == SIM_JOB_OK;

	sim_close(ms, sh->handle);
	if (sh->handle != (int)at.handle || at.index >= FILES) {
		msgb_free(msg);
		return;
	}
	at.handle = 0;
	if (!ok) {
		at.why = at.sw1;
		/* 94: no such file or record; 98: not allowed, or invalidated. */
		int result = at.sw1 == 0x94 || at.sw1 == 0x98 ? -ENOENT : -EIO;
		msgb_free(msg);
		/* One bad record doesn't hide the others; a card that is gone fails on the second too. */
		if (result == -EIO && !at.failed && more_records()) {
			at.failed = true;
			at.record++;
			next();
		} else {
			file_end(result);
		}
		return;
	}
	if (f->data)
		f->data(at.record, at.count, data, n);
	msgb_free(msg);
	if (more_records()) {
		at.record++;
		next();
	} else {
		file_end(at.failed ? -EIO : 0);
	}
}

/* Asks for the file or record that comes next. */
static void next(void) {
	while (at.index < FILES && !at.record && ((at.done >> at.index & 1) ||
	        (files[at.index].wanted && !files[at.index].wanted())))
		at.index++;
	if (!at.ms)
		return;
	if (at.index >= FILES) {
		round_end();
		return;
	}
	const struct l23_file *f = &files[at.index];
	if (!at.record) {
		at.failed = false;
		/* The list read again names its extensions again. */
		if (f->data == l23_fdn_record)
			at.done &= ~(2u << at.index);
		at.record = f->records;
		at.count = 0;
		at.valid = true;
	}
	at.sw1 = 0;
	at.handle = sim_open(at.ms, reply);
	struct msgb *msg = at.handle ? gsm_sim_msgb_alloc(at.handle,
	        f->records ? SIM_JOB_READ_RECORD : SIM_JOB_READ_BINARY) : NULL;
	if (!msg) {
		if (at.handle)
			sim_close(at.ms, at.handle);
		at.handle = 0;
		at.why = 0;
		file_end(-EIO);
		return;
	}
	struct sim_hdr *sh = (struct sim_hdr *)msg->data;
	sh->path[0] = f->dir;
	sh->path[1] = 0;
	sh->file = f->file;
	sh->rec_no = at.record;
	sh->rec_mode = 4; /* absolute */
	sim_job(at.ms, msg);
}

void osmo_l23_sim_answered(unsigned handle, uint8_t sw1) {
	if (at.handle && handle == at.handle)
		at.sw1 = sw1;
}

void osmo_l23_sim_selected(unsigned handle, uint8_t status, unsigned bytes, unsigned record) {
	if (!at.handle || handle != at.handle)
		return;
	at.valid = status & 1;
	if (record && at.record == 1)
		at.count = bytes / record;
}

static void forget(void) {
	osmo_timer_del(&at.timer);
	at.ms = NULL;
	at.handle = 0;
	at.index = FILES;
	at.record = 0;
	at.retries = at.unread = 0;
	at.done = 0;
	services_n = 0;
	phase = 0;
	toolkit_card(false);
	smss_n = 0;
	sms_reference = -1;
	sms_validity = 0xff;
	l23_fdn_change_forget();
	l23_fdn_forget();
	l23_waiting_forget();
	l23_names_forget();
}

static int on_signal(unsigned subsys, unsigned signal, void *handler, void *data) {
	(void)subsys;
	(void)handler;
	if (signal != S_L23_SUBSCR_SIM_ATTACHED && signal != S_L23_SUBSCR_SIM_DETACHED)
		return 0;
	forget();
	struct osmocom_ms *ms = data;
	if (signal == S_L23_SUBSCR_SIM_ATTACHED && ms->settings.sim_type == GSM_SIM_TYPE_L1PHY) {
		at.ms = ms;
		at.index = 0;
		next();
	}
	return 0;
}

bool l23_files_card(void) {
	return at.ms != NULL;
}

void l23_files_init(void) {
	osmo_timer_setup(&at.timer, again, NULL);
	forget();
	osmo_signal_register_handler(SS_L23_SUBSCR, on_signal, NULL);
}
