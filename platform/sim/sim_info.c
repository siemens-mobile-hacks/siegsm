/* SPDX-License-Identifier: MIT */
/*
 * The record behind siegsm/sim_info.h. It follows the commands as the card does: which file is
 * selected, and what an answer to a READ, an UPDATE, a SELECT or a STATUS says. Writers hold the
 * card's lock; a reader must not wait for a slow card, so each change and the copy out are made
 * with interrupts off, for some microseconds.
 */
#include <errno.h>
#include <string.h>

#include <siegsm/port/os.h>

#include "record.h"

#define EF_DIR 0x2F00u
#define EF_ADN 0x6F3Au
#define EF_FDN 0x6F3Bu
#define EF_SMS 0x6F3Cu
#define EF_BDN 0x6F4Du
#define EF_MSISDN 0x6F40u
#define EF_LND 0x6F44u
#define EF_SDN 0x6F49u

static struct sim_info rec = {.contacts_valid = -1, .barred_valid = -1, .usim = -1};
static uint8_t list_read[SIM_LISTS][32], list_used[SIM_LISTS][32]; /* a bit for each record */
static uint8_t sms_unread[32];
static uint16_t dir, file, asked; /* asked: by the SELECT whose response hasn't come */
static unsigned int newest;       /* rec.last as a ring: the place written last */
static int failing = -1;          /* the place of the failure a repair may still settle */
static bool gone;                 /* lost, and no command answered since */
static bool silent;               /* the last command had no answer, though the card starts */

static const struct {
	uint16_t id;
	uint8_t skip; /* the bytes in front, which aren't kept */
	uint8_t size;
	uint16_t at;
} ITEMS[SIM_ITEMS] = {
#define ITEM(id, skip, field) {id, skip, sizeof(rec.field), offsetof(struct sim_info, field)}
	[SIM_ITEM_ICCID] = ITEM(0x2FE2, 0, iccid),
	[SIM_ITEM_IMSI] = ITEM(0x6F07, 0, imsi),
	[SIM_ITEM_PHASE] = ITEM(0x6FAE, 0, phase),
	[SIM_ITEM_SERVICES] = ITEM(0x6F38, 0, services),
	[SIM_ITEM_OPERATOR] = ITEM(0x6F46, 0, operator),
	[SIM_ITEM_LANGUAGES] = ITEM(0x6F05, 0, languages),
	[SIM_ITEM_ADMIN] = ITEM(0x6FAD, 0, admin),
	[SIM_ITEM_LOCATION] = ITEM(0x6F7E, 4, location),
	[SIM_ITEM_ROUTING] = ITEM(0x6F53, 7, routing),
	[SIM_ITEM_PREFERRED] = ITEM(0x6F30, 0, preferred),
	[SIM_ITEM_PREFERRED_ACT] = ITEM(0x6F60, 0, preferred_act),
	[SIM_ITEM_FORBIDDEN] = ITEM(0x6F7B, 0, forbidden),
	[SIM_ITEM_SEARCH] = ITEM(0x6F31, 0, search),
};

static uint32_t now_s(void) {
	return (uint32_t)(siegsm_time_us() / 1000000u);
}

static int item_of(uint16_t id) {
	for (int i = 0; i < SIM_ITEMS; i++)
		if (ITEMS[i].id == id)
			return i;
	return -1;
}

static int list_of(uint16_t id) {
	static const uint16_t files[SIM_LISTS] = {[SIM_LIST_CONTACTS] = EF_ADN, [SIM_LIST_SMS] = EF_SMS,
	        [SIM_LIST_FIXED] = EF_FDN, [SIM_LIST_OWN] = EF_MSISDN, [SIM_LIST_SERVICE] = EF_SDN,
	        [SIM_LIST_DIALLED] = EF_LND};

	for (int i = 0; i < SIM_LISTS; i++)
		if (files[i] == id)
			return i;
	return -1;
}

static bool success(uint8_t sw1) {
	return sw1 == 0x90 || sw1 == 0x91 || sw1 == 0x9E || sw1 == 0x9F;
}

static bool code_command(uint8_t ins) {
	return ins == 0x20 || ins == 0x24 || ins == 0x26 || ins == 0x28 || ins == 0x2C;
}

/* What the files of the card before told. */
static void forget_card(void) {
	memset(rec.have, 0, sizeof(rec.have));
	memset(rec.missing, 0, sizeof(rec.missing));
	memset(rec.lists, 0, sizeof(rec.lists));
	memset(list_read, 0, sizeof(list_read));
	memset(list_used, 0, sizeof(list_used));
	memset(sms_unread, 0, sizeof(sms_unread));
	rec.contacts_valid = rec.barred_valid = rec.usim = -1;
}

/* n bytes of a file from offset on, read or written. */
static void bytes(int item, unsigned int offset, const uint8_t *data, unsigned int n) {
	uint8_t *to = (uint8_t *)&rec + ITEMS[item].at;
	unsigned int from = ITEMS[item].skip;

	if (item == SIM_ITEM_ICCID && offset == 0 && rec.have[item] != 0 &&
	    memcmp(to, data, n < rec.have[item] ? n : rec.have[item]) != 0)
		forget_card();
	for (unsigned int i = 0; i < n; i++) {
		unsigned int at = offset + i;

		if (at < from || at - from >= ITEMS[item].size)
			continue;
		to[at - from] = data[i];
		if (rec.have[item] == at - from)
			rec.have[item]++;
	}
	rec.missing[item / 8] &= (uint8_t)~(1u << item % 8);
}

static void mark(uint8_t *bits, unsigned int i, bool on) {
	if (on)
		bits[i / 8] |= (uint8_t)(1u << i % 8);
	else
		bits[i / 8] &= (uint8_t)~(1u << i % 8);
}

static uint8_t marked(const uint8_t bits[32]) {
	unsigned int n = 0;

	for (unsigned int i = 0; i < 32; i++)
		n += (unsigned int)__builtin_popcount(bits[i]);
	return (uint8_t)n;
}

/* A record of a list, by its number. A message's first byte is its status (GSM 11.11 10.5.3); an entry
 * has a name, or 14 bytes before its end the length of a number with its type (10.5.1). */
static void record(int list, uint8_t number, const uint8_t *data, unsigned int n) {
	bool used = false;

	if (list == SIM_LIST_SMS) {
		used = n != 0 && (data[0] & 1) != 0;
		mark(sms_unread, number, used && (data[0] & 7) == 3);
		rec.lists[list].unread = marked(sms_unread);
	} else if (n >= 14) {
		used = data[n - 14] > 1 && data[n - 14] <= 11;
		for (unsigned int i = 0; i < n - 14 && !used; i++)
			used = data[i] != 0xFF;
	}
	mark(list_read[list], number, true);
	mark(list_used[list], number, used);
	rec.lists[list].read = marked(list_read[list]);
	rec.lists[list].used = marked(list_used[list]);
}

/* The answer to a SELECT or a STATUS (GSM 11.11 9.2.1). */
static void header(const uint8_t *r, unsigned int n) {
	if (n >= 22 && (r[6] == 1 || r[6] == 2)) {
		rec.directory = true;
		rec.characteristics = r[13];
		memcpy(rec.codes, r + 18, sizeof(rec.codes));
	} else if (n >= 12 && r[6] == 4) {
		uint16_t id = (uint16_t)(r[4] << 8 | r[5]);
		int list = list_of(id);
		unsigned int size = (unsigned int)(r[2] << 8 | r[3]);

		if (id == EF_ADN)
			rec.contacts_valid = r[11] & 1;
		else if (id == EF_BDN)
			rec.barred_valid = r[11] & 1;
		if (list >= 0)
			rec.lists[list].absent = false;
		if (list >= 0 && n >= 15 && r[14] != 0)
			rec.lists[list].places = (uint8_t)(size / r[14] < 255u ? size / r[14] : 255u);
	}
}

/* A FETCHed command (GSM 11.14 section 11): D0, its length, then the details 81 03 number type
 * qualifier. */
static void toolkit(const uint8_t *r, unsigned int n) {
	unsigned int at = n > 1 && r[1] == 0x81 ? 3 : 2;

	rec.toolkit_commands++;
	if (n > at + 3 && r[0] == 0xD0 && (r[at] & 0x7F) == 0x01 && r[at + 3] == 0x01)
		rec.refreshes++;
}

/* USIM application IDs begin with the 3GPP's RID and the application's code. */
static bool names_usim(const uint8_t *r, unsigned int n) {
	static const uint8_t AID[] = {0xA0, 0x00, 0x00, 0x00, 0x87, 0x10, 0x02};

	for (unsigned int i = 0; i + sizeof(AID) <= n; i++)
		if (memcmp(r + i, AID, sizeof(AID)) == 0)
			return true;
	return false;
}

static uint16_t file_of(const uint8_t *apdu) {
	return apdu[1] == 0xA4 && apdu[4] == 2 ? (uint16_t)(apdu[5] << 8 | apdu[6]) : file ? file : dir;
}

static void failure(struct sim_failure f) {
	newest = (newest + 1) % SIM_FAILURES;
	f.at_s = now_s();
	rec.last[newest] = f;
	rec.failures++;
}

static void refused(const uint8_t *apdu, uint16_t sw) {
	uint16_t id = file_of(apdu);
	int item = item_of(id);
	unsigned int free = SIM_ANSWERS, i;

	if (item >= 0 && apdu[1] == 0xA4 && sw == 0x9404)
		mark(rec.missing, (unsigned int)item, true);
	if (list_of(id) >= 0 && apdu[1] == 0xA4 && sw == 0x9404)
		rec.lists[list_of(id)].absent = true;
	if (id == EF_DIR && sw == 0x9404)
		rec.usim = 0;
	for (i = 0; i < SIM_ANSWERS; i++) {
		struct sim_answer *a = &rec.answers[i];

		if (a->count == 0 && free == SIM_ANSWERS)
			free = i;
		if (a->count != 0 && a->sw == sw && a->file == id && a->ins == apdu[1])
			break;
	}
	if (i == SIM_ANSWERS && free < SIM_ANSWERS) {
		i = free;
		rec.answers[i] = (struct sim_answer){.sw = sw, .file = id, .ins = apdu[1]};
	}
	if (i == SIM_ANSWERS)
		rec.other_answers++;
	else if (rec.answers[i].count < UINT16_MAX)
		rec.answers[i].count++;
	if (sw == 0x9240 || sw >> 8 == 0x6F) {
		rec.troubles++;
		failure((struct sim_failure){.fault = SIM_FAULT_STATUS, .sw = sw, .ins = apdu[1], .file = id});
	} else if (code_command(apdu[1]) && (sw == 0x9804 || sw == 0x9840)) {
		failure((struct sim_failure){.fault = SIM_FAULT_CODE, .sw = sw, .ins = apdu[1]});
	}
}

static void selected(uint16_t id) {
	uint8_t kind = (uint8_t)(id >> 8);

	if (kind == 0x3F || kind == 0x7F || kind == 0x5F) {
		dir = id;
		file = 0;
	} else {
		file = id;
	}
	asked = id;
}

/* An accepted code has all its tries back (GSM 11.11 8.9 to 8.13), which the card tells only at the
 * next SELECT of a directory. */
static void code_taken(uint8_t ins, bool second) {
	uint8_t *code = rec.codes + (second ? 2 : 0);

	code[0] = (uint8_t)((code[0] & 0xF0) | 3u);
	if (ins == 0x2C)
		code[1] = (uint8_t)((code[1] & 0xF0) | 10u);
	if (ins == 0x26)
		rec.characteristics |= 0x80;
	else if (ins == 0x28 || (ins == 0x2C && !second))
		rec.characteristics &= 0x7F;
}

/* A command that the card took, with n bytes of data in its answer. */
static void taken(const uint8_t *apdu, size_t len, const uint8_t *resp, unsigned int n) {
	unsigned int offset = (unsigned int)(apdu[2] << 8 | apdu[3]);
	uint8_t ins = apdu[1];
	int item, list;

	if (ins == 0xA4) {
		if (len == 7)
			selected((uint16_t)(apdu[5] << 8 | apdu[6]));
		return;
	}
	item = item_of(file);
	list = list_of(file);
	if (ins == 0xF2 || (ins == 0xC0 && asked != 0))
		header(resp, n);
	else if (ins == 0xB0 && item >= 0)
		bytes(item, offset, resp, n);
	else if (ins == 0xD6 && item >= 0 && len == 5u + apdu[4])
		bytes(item, offset, apdu + 5, apdu[4]);
	else if (ins == 0xB2 && (apdu[3] & 7) == 4 && apdu[2] != 0 && list >= 0)
		record(list, apdu[2], resp, n);
	else if (ins == 0xDC && (apdu[3] & 7) == 4 && apdu[2] != 0 && list >= 0 && len == 5u + apdu[4])
		record(list, apdu[2], apdu + 5, apdu[4]);
	else if (ins == 0xB2 && file == EF_DIR)
		rec.usim = names_usim(resp, n) ? 1 : rec.usim;
	else if ((ins == 0x04 || ins == 0x44) && file == EF_ADN)
		rec.contacts_valid = ins == 0x44;
	else if ((ins == 0x04 || ins == 0x44) && file == EF_BDN)
		rec.barred_valid = ins == 0x44;
	else if (code_command(ins))
		code_taken(ins, apdu[3] == 2);
	else if (ins == 0x12)
		toolkit(resp, n);
	else if (ins == 0xC2)
		rec.toolkit_messages++;
	else
		goto done;
	rec.read_s = now_s();
done:
	asked = 0;
}

void sim_record_exchange(const uint8_t *apdu, size_t len, const uint8_t *resp, int n,
        unsigned int nulls, uint32_t took_us) {
	siegsm_irqstate_t state = siegsm_irq_save();

	rec.commands++;
	rec.sent += (uint32_t)len;
	rec.nulls += nulls;
	if (n == -ETIMEDOUT)
		rec.timeouts++;
	else if (n < 0)
		rec.line_errors++;
	if (n >= 2) {
		uint8_t sw1 = resp[n - 2], sw2 = resp[n - 1];

		silent = false;
		if (gone)
			rec.back_s = now_s();
		gone = false;
		rec.received += (uint32_t)n;
		rec.answered++;
		rec.answer_us += took_us;
		if (took_us > rec.slowest_us) {
			rec.slowest_us = took_us;
			rec.slowest_ins = apdu[1];
			rec.slowest_file = file_of(apdu);
		}
		if (sw1 == 0x92 && sw2 < 0x10)
			rec.memory_retries += sw2;
		if (success(sw1) || (sw1 == 0x92 && sw2 < 0x10))
			taken(apdu, len, resp, (unsigned int)n - 2u);
		else
			refused(apdu, (uint16_t)(sw1 << 8 | sw2));
	}
	siegsm_irq_restore(state);
}

void sim_record_failed(const uint8_t *apdu, int err) {
	siegsm_irqstate_t state = siegsm_irq_save();

	rec.failed++;
	failure((struct sim_failure){.fault = err == -ETIMEDOUT ? SIM_FAULT_TIMEOUT : SIM_FAULT_LINE,
	        .ins = apdu[1], .file = file_of(apdu)});
	failing = (int)newest;
	siegsm_irq_restore(state);
}

static void lost(void) {
	if (!gone) {
		rec.lost++;
		rec.lost_s = now_s();
	}
	gone = true;
	silent = false;
}

void sim_record_repair(bool worked, bool answers) {
	siegsm_irqstate_t state = siegsm_irq_save();

	if (worked) {
		rec.repaired++;
		if (failing >= 0)
			rec.last[failing].repaired = 1;
	} else if (answers) {
		silent = true;
	} else {
		lost();
	}
	failing = -1;
	siegsm_irq_restore(state);
}

void sim_record_stop(void) {
	siegsm_irqstate_t state = siegsm_irq_save();

	if (silent)
		lost();
	siegsm_irq_restore(state);
}

void sim_record_reset(int err) {
	if (err == -ETIMEDOUT)
		rec.resets_timeout++;
	else
		rec.resets_line++;
}

void sim_record_parity(unsigned int errors) {
	rec.parity += errors;
}

void sim_record_attempt(bool worked) {
	if (!worked)
		rec.failed_starts++;
}

void sim_record_start(const struct sim_status *s) {
	siegsm_irqstate_t state = siegsm_irq_save();
	bool same = rec.status.state == s->state;

	rec.status = *s;
	rec.up = s->state == SIM_UP;
	dir = 0x3F00;
	file = asked = 0;
	if (rec.up) {
		rec.seen = true;
	} else if (!same) {
		/* Not again for every try while there is no card. */
		failure((struct sim_failure){.fault = SIM_FAULT_START, .state = s->state});
	}
	siegsm_irq_restore(state);
}

void sim_record_clock_stop(void) {
	rec.clock_stops++;
}

void sim_record_read(struct sim_info *out) {
	siegsm_irqstate_t state = siegsm_irq_save();

	*out = rec;
	out->up = rec.up && !gone;
	if (failing >= 0)
		out->failed--;
	for (unsigned int i = 0; i < SIM_FAILURES; i++) {
		int at = (int)((newest + SIM_FAILURES - i) % SIM_FAILURES);

		out->last[i] = rec.last[at];
		if (at == failing)
			out->last[i].repaired = 2;
	}
	siegsm_irq_restore(state);
	out->now_s = now_s();
}
