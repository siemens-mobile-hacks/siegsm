/* SPDX-License-Identifier: MIT */
/* The SIM files that layer23's subscriber.c doesn't read (l23_files.c). All of it runs on layer23's
 * thread. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DF_GSM     0x7f20
#define DF_TELECOM 0x7f10

struct l23_file {
	uint16_t dir, file;
	bool records;         /* linear fixed or cyclic, else transparent */
	uint8_t most;         /* records read, 0: all */
	bool (*wanted)(void); /* asked when its turn comes; NULL: always */
	/* A transparent file (record 0 of 0), or record 1 to count. */
	void (*data)(unsigned record, unsigned count, const uint8_t *data, size_t n);
	/* The file's end: 0, -ENOENT (the card has or gives none), -EAGAIN (it could not be read, or not
	 * whole, and is read again after a while) or -EIO (the same, for the last time). valid: the file is not invalidated, as far as SELECT told. */
	void (*end)(int result, bool valid);
};

/* EF-SST: allocated and activated, and of a card whose phase has it. */
bool l23_sim_service(unsigned service);
/* EF-Phase: 0 (phase 1) to 3 (phase 2+). */
unsigned l23_sim_phase(void);

void l23_files_init(void);
/* The card is in use: subscriber.c has read all that it wants. */
bool l23_files_card(void);
/* Writes a file, or a record (from 1), of the card that was read last. A failure stays unknown. */
void l23_sim_update(uint16_t dir, uint16_t file, uint8_t record, const uint8_t *data, size_t n);

/* Keeps the TP-MR about to be sent in the card's EF-SMSS, if it has one. */
void l23_sms_reference_used(uint8_t reference);

/* l23_waiting.c */
void l23_waiting_forget(void);
void l23_waiting_status(unsigned record, unsigned count, const uint8_t *data, size_t n);
void l23_waiting_cphs(unsigned record, unsigned count, const uint8_t *data, size_t n);
void l23_waiting_end(int result, bool valid);

/* Reads the state and the list of fixed dialling once more. */
void l23_files_again_fdn(void);

/* l23_fdn.c */
bool l23_fdn_wanted(void);
bool l23_fdn_wanted_off(void);
bool l23_fdn_on(void);
void l23_fdn_forget(void);
void l23_fdn_phonebook(int result, bool valid);
void l23_fdn_record(unsigned record, unsigned count, const uint8_t *data, size_t n);
void l23_fdn_records_end(int result, bool valid);
bool l23_fdn_extended(void);
void l23_fdn_extension(unsigned record, unsigned count, const uint8_t *data, size_t n);
void l23_fdn_extensions_end(int result, bool valid);
/* The record of EF-FDN with this name and number, n its length (at most 255): 0, -EINVAL, -EILSEQ (the
 * name is no UTF-8), -E2BIG (the number) or -ENAMETOOLONG. */
int l23_fdn_encode(const char *name, const char *number, uint8_t *out, size_t *n);
/* The card took a record. The EXT2 record that nothing refers to any more, or 0. */
unsigned l23_fdn_written(unsigned record, const uint8_t *data, size_t n);
void l23_fdn_switched(bool on);
void l23_fdn_unsure(void);

/* l23_look.c: reads the card's files for siegsm/sim_info.h, all or those not known yet; ms NULL: no phone
 * to read with. */
struct osmocom_ms;
void l23_look_run(struct osmocom_ms *ms, bool all);
void l23_look_queued(void);
void l23_look_stop(void); /* GSM is turned off */

/* l23_fdn_edit.c. A job's end is told on layer23's thread. */
struct osmocom_ms;
struct l23_fdn_change;
void l23_fdn_change_run(struct osmocom_ms *ms, struct l23_fdn_change *change);
void l23_fdn_change_forget(void);

/* l23_sim.c: hands it to layer23's thread, which gives it to l23_fdn_change_run(). -ENOTCONN: no app
 * running; -EBUSY: another code or change waits. */
int l23_sim_change_queue(struct l23_fdn_change *change);
