/* SPDX-License-Identifier: MIT */
/*
 * Fixed dialling (FW89's doc/hw/stock-sim.md, section 2): on while the card's EF-ADN is invalidated;
 * then only the numbers that begin with one of EF-FDN's are allowed. Until the card has told, and
 * without its list, everything is refused; a card that can't tell counts as one with it off, as in
 * the stock (facts 2.24 to 2.26).
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <siegsm/l23/osmo_l23_fdn.h>

#include "l23_files.h"

#define NO_EXT     0xff
#define TON_INTERNATIONAL 1
#define TON_NATIONAL      2
#define ANY_DIGIT         0xd

struct entry {
	uint8_t ton, n, ext; /* ext: the EXT2 record that must still come, NO_EXT: none; n 0: empty */
	uint8_t digits[20];  /* BCD, the first in the low nibble */
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static enum { UNKNOWN, OFF, LOADING, ON } state;
static struct entry *list;
static unsigned list_n;

/* Called under the lock. */
static void drop(void) {
	free(list);
	list = NULL;
	list_n = 0;
}

void l23_fdn_forget(void) {
	pthread_mutex_lock(&lock);
	drop();
	state = UNKNOWN;
	pthread_mutex_unlock(&lock);
}

static void set(int now) {
	pthread_mutex_lock(&lock);
	state = now;
	pthread_mutex_unlock(&lock);
}

bool l23_fdn_wanted(void) {
	if (l23_sim_service(3))
		return true;
	set(OFF);
	return false;
}

/* EF-ADN's end. Its records can't be read while it is invalidated: only its status counts. */
void l23_fdn_phonebook(int result, bool valid) {
	if (!valid) {
		if (!l23_fdn_on()) {
			set(LOADING);
			printf("telephony: fixed dialling on\n");
		}
	} else if (!result || result == -ENOENT) {
		set(OFF);
	} else if (!l23_fdn_on()) { /* what the card said once stands */
		if (result == -EIO)
			printf("telephony: the SIM doesn't tell whether fixed dialling is on: calls allowed\n");
		set(OFF);
	}
}

bool l23_fdn_on(void) {
	pthread_mutex_lock(&lock);
	bool on = state == LOADING || state == ON;
	pthread_mutex_unlock(&lock);
	return on;
}

/* The digits of n bytes BCD appended to the entry; the first filler ends them. */
static void append(struct entry *e, const uint8_t *bcd, size_t n) {
	for (size_t i = 0; i < 2 * n && e->n < 2 * sizeof(e->digits); i++) {
		uint8_t digit = bcd[i / 2] >> (i % 2 * 4) & 15;
		if (digit == 15)
			return;
		e->digits[e->n / 2] |= (uint8_t)(digit << (e->n % 2 * 4));
		e->n++;
	}
}

/* GSM 11.11 10.4.1: a name, then the length with the type of number, the type, ten bytes of
 * digits, two of configuration and the extension. */
void l23_fdn_record(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	pthread_mutex_lock(&lock);
	if (count != list_n) {
		drop();
		list = calloc(count, sizeof(*list));
		list_n = list ? count : 0;
	}
	if (record && record <= list_n && n >= 14) {
		struct entry *e = &list[record - 1];
		const uint8_t *number = data + n - 14;
		*e = (struct entry){.ext = NO_EXT};
		if (number[0] > 1 && number[0] <= 11) {
			e->ton = number[1] >> 4 & 7;
			append(e, number + 2, number[0] - 1u);
			if (e->n)
				e->ext = number[13];
		}
	}
	pthread_mutex_unlock(&lock);
}

void l23_fdn_records_end(int result, bool valid) {
	(void)valid;
	pthread_mutex_lock(&lock);
	unsigned numbers = 0;
	for (unsigned i = 0; i < list_n; i++)
		numbers += list[i].n > 0;
	bool wait = result == -EAGAIN && !numbers;
	if (!wait)
		state = ON;
	pthread_mutex_unlock(&lock);
	if (!wait)
		printf("telephony: fixed dialling: %u numbers\n", numbers);
}

bool l23_fdn_extended(void) {
	bool some = false;

	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < list_n; i++)
		some |= list[i].n && list[i].ext != NO_EXT;
	pthread_mutex_unlock(&lock);
	return some;
}

/* GSM 11.11 10.5.10: 02, the length, ten bytes with the digits after the twentieth, and the next
 * record, which FW89 doesn't follow: 40 digits are more than can be dialled. */
void l23_fdn_extension(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)count;
	if (n < 13 || data[0] != 2 || data[1] > 10)
		return;
	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < list_n; i++) {
		if (!list[i].n || list[i].ext != record)
			continue;
		append(&list[i], data + 2, data[1]);
		list[i].ext = NO_EXT;
	}
	pthread_mutex_unlock(&lock);
}

/* An entry whose end is missing allows nothing. */
void l23_fdn_extensions_end(int result, bool valid) {
	(void)result;
	(void)valid;
}

/* National and unknown are one. */
static uint8_t kind(uint8_t ton) {
	return ton == TON_NATIONAL ? 0 : ton;
}

static bool begins(const char *dialled, uint8_t ton, const struct entry *e) {
	static const char symbols[] = "0123456789*#abc";

	if (!e->n || e->ext != NO_EXT || kind(e->ton) != ton)
		return false;
	for (unsigned i = 0; i < e->n; i++) {
		uint8_t digit = e->digits[i / 2] >> (i % 2 * 4) & 15;
		if (!dialled[i] || (digit != ANY_DIGIT && dialled[i] != symbols[digit]))
			return false;
	}
	return true;
}

int osmo_l23_fdn_check(const char *number) {
	char dialled[64];
	size_t n = 0;
	uint8_t ton = 0;
	int ret = -EACCES;

	while (*number == ' ')
		number++;
	if (*number == '+') {
		ton = TON_INTERNATIONAL;
		number++;
	}
	for (; *number && n < sizeof(dialled) - 1; number++)
		if (*number != ' ')
			dialled[n++] = *number;
	dialled[n] = '\0';

	pthread_mutex_lock(&lock);
	if (state == OFF)
		ret = 0;
	else if (state != ON)
		ret = -EAGAIN;
	for (unsigned i = 0; ret == -EACCES && i < list_n; i++)
		if (begins(dialled, ton, &list[i]))
			ret = 0;
	pthread_mutex_unlock(&lock);
	return ret;
}

int osmo_l23_fdn_state(void) {
	pthread_mutex_lock(&lock);
	int ret = state == UNKNOWN ? -1 : state != OFF;
	pthread_mutex_unlock(&lock);
	return ret;
}
