/* SPDX-License-Identifier: MIT */
/* The SIM files that layer23's subscriber.c doesn't read (l23_files.c). All of it runs on layer23's
 * thread. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct l23_file {
	uint16_t dir, file;
	bool records;         /* linear fixed or cyclic, else transparent */
	uint8_t most;         /* records read, 0: all */
	bool (*wanted)(void); /* asked when its turn comes; NULL: always */
	/* A transparent file (record 0 of 0), or record 1 to count. */
	void (*data)(unsigned record, unsigned count, const uint8_t *data, size_t n);
	/* The file's end: 0, -ENOENT (the card has or gives none) or -EIO (it didn't answer: all files
	 * are read again after a while). valid: the file is not invalidated, as far as SELECT told. */
	void (*end)(int result, bool valid);
};

/* EF-SST: allocated and activated, and of a card whose phase has it. */
bool l23_sim_service(unsigned service);
/* EF-Phase: 0 (phase 1) to 3 (phase 2+). */
unsigned l23_sim_phase(void);

void l23_files_init(void);

/* Keeps the TP-MR about to be sent in the card's EF-SMSS, if it has one. */
struct osmocom_ms;
void l23_sms_reference_used(struct osmocom_ms *ms, uint8_t reference);

/* l23_fdn.c */
bool l23_fdn_wanted(void);
bool l23_fdn_on(void);
void l23_fdn_forget(void);
void l23_fdn_phonebook(int result, bool valid);
void l23_fdn_record(unsigned record, unsigned count, const uint8_t *data, size_t n);
void l23_fdn_records_end(int result, bool valid);
bool l23_fdn_extended(void);
void l23_fdn_extension(unsigned record, unsigned count, const uint8_t *data, size_t n);
void l23_fdn_extensions_end(int result, bool valid);
