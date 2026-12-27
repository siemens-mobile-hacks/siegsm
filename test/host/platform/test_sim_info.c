/* SPDX-License-Identifier: MIT */
/* What siegsm/sim_info.h tells: the files as they pass, no secret of theirs, and the line's
 * failures and repairs through the real card.c. */
#include "fake_card.h"

#include "record.h"

static struct sim_info i;

/* A command and its answer, as card.c reports them. */
static void told(const uint8_t *cmd, size_t len, const void *data, unsigned n, uint16_t sw) {
	uint8_t resp[SIM_APDU_MAX + 2];

	memcpy(resp, data, n);
	resp[n] = (uint8_t)(sw >> 8);
	resp[n + 1] = (uint8_t)sw;
	sim_record_exchange(cmd, len, resp, (int)n + 2, 0, 1000);
}

static void select_told(uint16_t id, uint16_t sw) {
	told((uint8_t[]){0xa0, 0xa4, 0, 0, 2, (uint8_t)(id >> 8), (uint8_t)id}, 7, "", 0, sw);
}

static void read_told(uint16_t id, const void *data, uint8_t n) {
	select_told(id, 0x9f0f);
	told((uint8_t[]){0xa0, 0xb0, 0, 0, n}, 5, data, n, 0x9000);
}

/* SELECT's answer about an EF. */
static void file_told(uint16_t id, unsigned size, uint8_t record, bool valid) {
	uint8_t r[15] = {0, 0, (uint8_t)(size >> 8), (uint8_t)size, (uint8_t)(id >> 8), (uint8_t)id, 4};

	r[11] = valid;
	r[13] = record != 0;
	r[14] = record;
	select_told(id, 0x9f0f);
	told((uint8_t[]){0xa0, 0xc0, 0, 0, 15}, 5, r, 15, 0x9000);
}

static bool holds(const void *needle, size_t n) {
	const uint8_t *at = (const uint8_t *)&i;

	for (size_t k = 0; k + n <= sizeof(i); k++)
		if (!memcmp(at + k, needle, n))
			return true;
	return false;
}

static void files(void) {
	static const uint8_t iccid[10] = {0x98, 0x10, 0x32, 0x54, 0x76, 0x98, 0x10, 0x32, 0x54, 0xf6};
	static const uint8_t other[10] = {0x98, 0x99};
	static const uint8_t loci[11] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0xf1, 0x10, 0x12, 0x34, 0xff, 0};
	static const uint8_t kc[9] = {0xc0, 0xff, 0xee, 0xc0, 0xff, 0xee, 0xc0, 0xff, 1};
	static const uint8_t pin[13] = {0xa0, 0x20, 0, 1, 8, '4', '7', '1', '1', 0xff, 0xff, 0xff, 0xff};
	uint8_t dir[22] = {[4] = 0x7f, [5] = 0x20, [6] = 2, [13] = 0x05, [18] = 0x82, [19] = 0x8a, [20] = 0x03,
	                   [21] = 0x8a};

	sim_info(&i);
	assert(!i.commands && !i.have[SIM_ITEM_ICCID] && i.contacts_valid == -1 && i.usim == -1);
	read_told(0x2fe2, iccid, 10);
	read_told(0x6fae, "\3", 1);
	read_told(0x6f7e, loci, 11);
	read_told(0x6f20, kc, 9);
	sim_info(&i);
	assert(i.have[SIM_ITEM_ICCID] == 10 && !memcmp(i.iccid, iccid, 10) && i.phase == 3);
	assert(i.have[SIM_ITEM_LOCATION] == 7 && !memcmp(i.location, loci + 4, 7));
	assert(!holds(loci, 4) && !holds(kc, 6));

	/* The directory's answer, then a PIN: its digits stay out, its tries come back. */
	select_told(0x7f20, 0x9f16);
	told((uint8_t[]){0xa0, 0xc0, 0, 0, 22}, 5, dir, 22, 0x9000);
	sim_info(&i);
	assert(i.directory && i.codes[0] == 0x82 && i.codes[2] == 0x03 && i.characteristics == 0x05);
	told(pin, sizeof(pin), "", 0, 0x9000);
	sim_info(&i);
	assert(i.codes[0] == 0x83 && !holds(pin + 5, 4));
	told(pin, sizeof(pin), "", 0, 0x9804);
	sim_info(&i);
	assert(i.failures == 1 && i.last[0].fault == SIM_FAULT_CODE && i.last[0].sw == 0x9804 && !i.troubles);

	/* What the phone writes counts as read. */
	static const uint8_t update[16] = {0xa0, 0xd6, 0, 0, 11, 1, 2, 3, 4, 0x00, 0xf1, 0x10, 0x56, 0x78, 0xff, 2};
	select_told(0x6f7e, 0x9f0f);
	told(update, sizeof(update), "", 0, 0x9202);
	sim_info(&i);
	assert(i.location[3] == 0x56 && i.location[6] == 2 && i.memory_retries == 2);

	/* Lists: places, those read, those taken; a record read twice counts once. */
	uint8_t sms[176] = {3}, name[30];
	memset(name, 0xff, sizeof(name));
	file_told(0x6f3c, 10 * 176, 176, true);
	told((uint8_t[]){0xa0, 0xb2, 1, 4, 176}, 5, sms, 176, 0x9000);
	told((uint8_t[]){0xa0, 0xb2, 1, 4, 176}, 5, sms, 176, 0x9000);
	sms[0] = 0;
	told((uint8_t[]){0xa0, 0xb2, 2, 4, 176}, 5, sms, 176, 0x9000);
	file_told(0x6f3a, 250 * 30, 30, false);
	told((uint8_t[]){0xa0, 0xb2, 250, 4, 30}, 5, name, 30, 0x9000);
	name[29] = 0; /* no entry: only its last byte, which points to an extension */
	told((uint8_t[]){0xa0, 0xb2, 248, 4, 30}, 5, name, 30, 0x9000);
	name[16] = 7; /* a number without a name */
	told((uint8_t[]){0xa0, 0xb2, 249, 4, 30}, 5, name, 30, 0x9000);
	name[16] = 0xff;
	name[0] = 'A'; /* a name without a number */
	told((uint8_t[]){0xa0, 0xb2, 247, 4, 30}, 5, name, 30, 0x9000);
	select_told(0x6f49, 0x9404);
	sim_info(&i);
	assert(i.lists[SIM_LIST_SMS].unread == 1 && i.lists[SIM_LIST_SMS].places == 10 && i.lists[SIM_LIST_SMS].read == 2 && i.lists[SIM_LIST_SMS].used == 1);
	assert(i.lists[SIM_LIST_CONTACTS].places == 250 && i.lists[SIM_LIST_CONTACTS].read == 4 &&
	       i.lists[SIM_LIST_CONTACTS].used == 2 && i.lists[SIM_LIST_SERVICE].absent &&
	       !i.lists[SIM_LIST_OWN].absent && i.contacts_valid == 0);

	/* No such file, the same one again, and the card's own trouble. */
	select_told(0x6f7b, 0x9404);
	select_told(0x6f7b, 0x9404);
	select_told(0x2f00, 0x9404);
	select_told(0x6f46, 0x6f00);
	sim_info(&i);
	assert(i.missing[SIM_ITEM_FORBIDDEN / 8] >> SIM_ITEM_FORBIDDEN % 8 & 1 && i.usim == 0);
	unsigned found = 0;
	for (unsigned k = 0; k < SIM_ANSWERS; k++)
		found += i.answers[k].sw == 0x9404 && i.answers[k].file == 0x6f7b ? i.answers[k].count : 0;
	assert(found == 2 && i.troubles == 1 && i.last[0].sw == 0x6f00 && i.last[0].file == 0x6f46);
	/* More kinds than places: none is lost from the sum. */
	for (uint16_t id = 0x6e00; id < 0x6e00 + SIM_ANSWERS; id++)
		select_told(id, 0x9404);
	sim_info(&i);
	assert(i.other_answers >= 1);

	/* A USIM's directory; the Toolkit's REFRESH and another command. */
	static const uint8_t app[] = {0x61, 0x0b, 0x4f, 0x09, 0xa0, 0, 0, 0, 0x87, 0x10, 0x02, 0xff, 0x49};
	static const uint8_t refresh[] = {0xd0, 9, 0x81, 3, 1, 0x01, 4, 0x82, 2, 0x81, 0x82};
	static const uint8_t text[] = {0xd0, 9, 0x81, 3, 1, 0x21, 0, 0x82, 2, 0x81, 0x82};
	select_told(0x2f00, 0x9f0f);
	told((uint8_t[]){0xa0, 0xb2, 1, 4, sizeof(app)}, 5, app, sizeof(app), 0x9000);
	told((uint8_t[]){0xa0, 0x12, 0, 0, sizeof(refresh)}, 5, refresh, sizeof(refresh), 0x9000);
	told((uint8_t[]){0xa0, 0x12, 0, 0, sizeof(text)}, 5, text, sizeof(text), 0x9000);
	sim_info(&i);
	assert(i.usim == 1 && i.toolkit_commands == 2 && i.refreshes == 1);

	/* Another card: nothing of the first one stays. */
	read_told(0x2fe2, other, 10);
	sim_info(&i);
	assert(i.have[SIM_ITEM_ICCID] == 10 && !i.have[SIM_ITEM_PHASE] && !i.lists[SIM_LIST_SMS].places && i.usim == -1);
	assert(!memcmp(i.iccid, other, 10));
}

static uint8_t resp[SIM_APDU_MAX + 2];
static int status(void) {
	return sim_apdu((uint8_t[]){0xa0, 0xf2, 0, 0, 22}, 5, resp, sizeof(resp));
}

static void line(void) {
	struct sim_atr atr;

	card_insert(1);
	card.pin_off = true;
	card.gone = true;
	now_us = 5000000;
	sim_info(&i);
	uint32_t failures = i.failures, commands = i.commands, starts = i.failed_starts;
	/* No card: one line, however often it is tried. */
	assert(sim_start(&atr) != 0 && sim_start(&atr) != 0);
	sim_info(&i);
	assert(!i.up && !i.seen && i.status.state == SIM_NO_ATR && i.status.attempts == 3);
	assert(i.failures == failures + 1 && i.last[0].fault == SIM_FAULT_START && i.last[0].state == SIM_NO_ATR);
	assert(i.failed_starts == starts + 6 && !i.lost);

	card.gone = false;
	assert(sim_start(&atr) == 0 && status() == 24);
	sim_info(&i);
	assert(i.up && i.seen && i.pin_open && i.commands == commands + 1 && !i.failed);

	/* An answer lost and repeated. */
	card.lose = 0xf2;
	card.lose_times = 1;
	assert(status() == 24);
	sim_info(&i);
	assert(i.failed == 1 && i.repaired == 1 && i.timeouts == 1 && i.resets_timeout == 1 && !i.lost);
	assert(i.last[0].fault == SIM_FAULT_TIMEOUT && i.last[0].ins == 0xf2 && i.last[0].repaired);

	/* A PIN whose answer was lost isn't repeated: failed, but the card is there. */
	card.pin_off = false;
	card.lose = 0x20;
	card.lose_times = 1;
	assert(sim_apdu((uint8_t[]){0xa0, 0x20, 0, 1, 8, '1', '2', '3', '4', 0xff, 0xff, 0xff, 0xff}, 13, resp,
	                sizeof(resp)) < 0);
	sim_info(&i);
	assert(i.up && i.failed == 2 && i.repaired == 1 && !i.lost && !i.last[0].repaired);
	card.pin_off = true;

	/* While a command is still being repeated it is no error yet. */
	sim_record_failed((uint8_t[]){0xa0, 0xf2, 0, 0, 22}, -ETIMEDOUT);
	sim_info(&i);
	assert(i.failed == 2 && i.last[0].ins == 0xf2 && i.last[0].repaired == 2);
	sim_record_repair(true, true);
	sim_info(&i);
	assert(i.failed == 3 && i.repaired == 2 && i.last[0].repaired == 1);

	/* The card gone in the middle: lost, and back later. */
	card.gone_after = 0xf2;
	assert(status() == -ETIMEDOUT);
	sim_info(&i);
	assert(!i.up && i.seen && i.failed == 4 && i.repaired == 2 && i.lost == 1 && i.lost_s >= 5 && !i.back_s);
	assert(i.last[0].fault == SIM_FAULT_START && i.last[1].fault == SIM_FAULT_TIMEOUT && !i.last[1].repaired);
	sim_stop();
	now_us += 60000000;
	card.gone = false;
	assert(sim_start(&atr) == 0 && status() == 24);
	sim_info(&i);
	assert(i.up && i.pin_open && i.back_s >= i.lost_s + 60 && i.lost == 1 && i.now_s == i.back_s);

	/* It starts, but answers no command: lost once it is switched off for that. */
	unsigned failed = i.failed;
	card.lose = 0xf2;
	card.lose_times = 100;
	assert(status() == -ETIMEDOUT);
	sim_info(&i);
	assert(i.up && i.failed == failed + 1 && i.lost == 1);
	sim_stop();
	sim_info(&i);
	assert(!i.up && i.lost == 2 && i.lost_s > i.back_s);
	/* Another try to start it: its ATR alone doesn't bring it back. */
	now_us += 1000000;
	assert(sim_start(&atr) == 0 && status() == -ETIMEDOUT);
	sim_info(&i);
	assert(!i.up && i.lost == 2 && i.back_s < i.lost_s);
	sim_stop();
	card.lose_times = 0;
	now_us += 60000000;
	assert(sim_start(&atr) == 0 && status() == 24);
	sim_stop();
	sim_info(&i);
	assert(i.lost == 2 && i.back_s >= i.lost_s + 60);
	assert(sim_start(&atr) == 0);

	/* The last failures only, the newest first. */
	card.lose = 0xf2;
	for (unsigned k = 0; k < SIM_FAILURES + 3; k++) {
		now_us += 1000000;
		card.lose_times = 1;
		assert(status() == 24);
	}
	sim_info(&i);
	for (unsigned k = 0; k + 1 < SIM_FAILURES; k++)
		assert(i.last[k].at_s > i.last[k + 1].at_s && i.last[k].repaired);
	assert(i.failures > SIM_FAILURES && i.failed == 6 + SIM_FAILURES + 3);
	assert(i.answered && i.slowest_us && i.answer_us / i.answered <= i.slowest_us);
}

int main(void) {
	files();
	line();
	return 0;
}
