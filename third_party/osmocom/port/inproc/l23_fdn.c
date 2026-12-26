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

#include "../../../../src/text.h"
#include "l23_files.h"

#define NO_EXT     0xff
#define TON_INTERNATIONAL 1
#define TON_NATIONAL      2
#define ANY_DIGIT         0xd
#define NUMBER_BYTES      14 /* of a record; its name is before them */
#define NAME_OCTETS       ((L23_FDN_NAME - 1) / 3 - 1) /* that surely fit */

/* A BCD digit's character. */
static const char symbols[] = "0123456789*#a?c";

struct entry {
	uint8_t ton, n, ext; /* ext: the EXT2 record that must still come, NO_EXT: none; n 0: empty */
	uint8_t digits[20];  /* BCD, the first in the low nibble */
	uint8_t extension;   /* its EXT2 record, also once that is read; NO_EXT: none */
	bool read;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static enum { UNKNOWN, OFF, LOADING, ON } state;
static struct entry *list;
static unsigned list_n;
static uint8_t *names; /* list_n alpha identifiers of name_n octets */
static size_t name_n;
/* 0: the list is as complete as it gets; -EAGAIN: not yet; -ENOTSUP: the card has no such service. */
static int listed = -EAGAIN;

/* Called under the lock. */
static void drop(void) {
	free(list);
	free(names);
	list = NULL;
	names = NULL;
	list_n = 0;
	name_n = 0;
}

void l23_fdn_forget(void) {
	pthread_mutex_lock(&lock);
	drop();
	state = UNKNOWN;
	listed = -EAGAIN;
	pthread_mutex_unlock(&lock);
}

static void set(int now) {
	pthread_mutex_lock(&lock);
	state = now;
	pthread_mutex_unlock(&lock);
}

bool l23_fdn_wanted(void) {
	bool has = l23_sim_service(3);

	pthread_mutex_lock(&lock);
	if (!has) {
		state = OFF;
		listed = -ENOTSUP;
	} else if (listed == -ENOTSUP) { /* the table of services was read late */
		listed = -EAGAIN;
	}
	pthread_mutex_unlock(&lock);
	return has;
}

/* While it is off the list is only there to be shown and edited: it is read after everything else. */
bool l23_fdn_wanted_off(void) {
	pthread_mutex_lock(&lock);
	bool yes = state == OFF && listed == -EAGAIN;
	pthread_mutex_unlock(&lock);
	return yes;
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
	if (n >= NUMBER_BYTES && (count != list_n || n - NUMBER_BYTES != name_n)) {
		drop();
		name_n = n - NUMBER_BYTES;
		list = calloc(count, sizeof(*list));
		names = calloc(count, name_n + 1);
		if (list && names)
			list_n = count;
		else
			drop();
	}
	if (record && record <= list_n && n == name_n + NUMBER_BYTES) {
		struct entry *e = &list[record - 1];
		const uint8_t *number = data + name_n;
		*e = (struct entry){.ext = NO_EXT, .extension = NO_EXT, .read = true};
		memcpy(names + (record - 1) * name_n, data, name_n);
		if (number[0] > 1 && number[0] <= 11) {
			e->ton = number[1] >> 4 & 7;
			append(e, number + 2, number[0] - 1u);
			if (e->n)
				e->ext = e->extension = number[13];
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
	bool ready = state == LOADING && (result != -EAGAIN || numbers);
	if (ready)
		state = ON;
	listed = result == -EAGAIN ? -EAGAIN : 0;
	pthread_mutex_unlock(&lock);
	if (ready)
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

int osmo_l23_fdn_count(void) {
	pthread_mutex_lock(&lock);
	int ret = listed ? listed : (int)list_n;
	pthread_mutex_unlock(&lock);
	return ret;
}

int osmo_l23_fdn_get(unsigned record, struct l23_fdn_entry *out) {
	pthread_mutex_lock(&lock);
	int ret = listed ? listed : !record || record > list_n ? -EINVAL : !list[record - 1].read ? -EIO : 0;
	if (!ret) {
		const struct entry *e = &list[record - 1];
		char *p = out->number;
		size_t n = name_n < NAME_OCTETS ? name_n : NAME_OCTETS;
		*out = (struct l23_fdn_entry){0};
		(void)stk_alpha(names + (record - 1) * name_n, n, out->name, sizeof(out->name));
		if (e->n && e->ton == TON_INTERNATIONAL)
			*p++ = '+';
		for (unsigned i = 0; i < e->n; i++)
			if ((*p = symbols[e->digits[i / 2] >> (i % 2 * 4) & 15]) != 0)
				p++;
		out->cut = e->n && e->ext != NO_EXT;
	}
	pthread_mutex_unlock(&lock);
	return ret;
}

int l23_fdn_encode(const char *name, const char *number, uint8_t *out, size_t *n) {
	bool international = *number == '+';
	size_t digits = strlen(number += international);

	pthread_mutex_lock(&lock);
	size_t name_max = name_n;
	pthread_mutex_unlock(&lock);
	*n = name_max + NUMBER_BYTES;
	memset(out, 0xff, *n);
	if (!digits) /* no number: the record is empty, whatever the name (stock-sim.md 2.13) */
		return international ? -EINVAL : 0;
	if (digits > 20)
		return -E2BIG;
	int len = stk_alpha_encode(name, out, name_max);
	if (len < 0)
		return len == -E2BIG ? -ENAMETOOLONG : len;
	uint8_t *p = out + name_max;
	p[0] = (uint8_t)(1 + (digits + 1) / 2);
	p[1] = international ? 0x91 : 0x81;
	for (size_t i = 0; i < digits; i++) {
		const char *symbol = strchr(symbols, number[i]);
		if (!symbol)
			return -EINVAL;
		uint8_t code = (uint8_t)(symbol - symbols);
		p[2 + i / 2] = i % 2 ? (uint8_t)(code << 4 | (p[2 + i / 2] & 15)) : (uint8_t)(0xf0 | code);
	}
	return 0;
}

unsigned l23_fdn_written(unsigned record, const uint8_t *data, size_t n) {
	unsigned free_record = 0;

	pthread_mutex_lock(&lock);
	unsigned count = list_n;
	if (record <= count && list[record - 1].extension != NO_EXT) {
		free_record = list[record - 1].extension;
		for (unsigned i = 0; i < count; i++)
			if (i != record - 1 && list[i].extension == free_record)
				free_record = 0;
	}
	pthread_mutex_unlock(&lock);
	if (record <= count)
		l23_fdn_record(record, count, data, n);
	return free_record;
}

void l23_fdn_switched(bool on) {
	pthread_mutex_lock(&lock);
	bool unread = listed == -EAGAIN;
	state = !on ? OFF : unread ? LOADING : ON;
	pthread_mutex_unlock(&lock);
	if (unread)
		l23_files_again_fdn();
	printf("telephony: fixed dialling %s\n", on ? "on" : "off");
}

/* What the card has is not certain: its files are read again. */
void l23_fdn_unsure(void) {
	pthread_mutex_lock(&lock);
	if (listed != -ENOTSUP)
		listed = -EAGAIN;
	pthread_mutex_unlock(&lock);
	l23_files_again_fdn();
}
