/* SPDX-License-Identifier: MIT */
/* A card as layer23's sim.c sees it: files answered command by command (GSM 11.11 section 9). */
#pragma once

#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct card_file {
	uint16_t dir, id;
	uint8_t record; /* its length, 0: transparent */
	unsigned size;
	const uint8_t *data;
	uint8_t *own; /* data after an UPDATE */
	bool invalid;
	bool pin2;    /* CHV2 to change it */
};

#define CARD_FILES 32
static struct {
	struct card_file files[CARD_FILES];
	unsigned n;
	uint16_t dir;
	struct card_file *ef;
	uint8_t response[22];
	unsigned commands, rehabilitated;
	/* The last UPDATE: its file, record (0: transparent) and data. */
	uint16_t updated;
	uint8_t updated_record, written[255], written_n;
	unsigned updates;
	uint16_t silent;      /* no answer once this file is selected */
	uint16_t unreachable; /* SELECT of this file ends in 92 40 */
	uint8_t bad_record;   /* of the silent file: only this one */
	bool no_rehabilitation;
	unsigned pin2_verifies, pin2_tries;
	bool pin2_open; /* CHV2 passed */
	uint8_t lost;   /* this command works, but its answer is lost */
} card;

static struct card_file *card_file(uint16_t id) {
	for (unsigned i = 0; i < card.n; i++)
		if (card.files[i].id == id)
			return &card.files[i];
	return NULL;
}

static void card_put(uint16_t dir, uint16_t id, uint8_t record, const void *data, unsigned size) {
	struct card_file *f = card_file(id);

	if (!f) {
		assert(card.n < CARD_FILES);
		f = &card.files[card.n++];
	}
	free(f->own);
	*f = (struct card_file){.dir = dir, .id = id, .record = record, .size = size, .data = data};
}

/* The answer to one command into out; its length. */
static size_t card_answer(const uint8_t *c, size_t n, uint8_t *out) {
	size_t len = 0;
	uint8_t sw1 = 0x90, sw2 = 0;

	assert(n >= 5 && c[0] == 0xa0);
	card.commands++;
	switch (c[1]) {
	case 0xa4: {
		uint16_t id = (uint16_t)(c[5] << 8 | c[6]);
		memset(card.response, 0, sizeof(card.response));
		if (c[5] == 0x3f || c[5] == 0x7f) {
			card.dir = id;
			card.ef = NULL;
			memcpy(card.response + 4, c + 5, 2);
			card.response[6] = c[5] == 0x3f ? 1 : 2;
			card.response[18] = card.response[20] = 0x83;
			sw1 = 0x9f;
			sw2 = 22;
			break;
		}
		struct card_file *f = card_file(id);
		if (id == card.unreachable) {
			sw1 = 0x92;
			sw2 = 0x40;
			break;
		}
		if (!f || f->dir != card.dir) {
			sw1 = 0x94;
			sw2 = 0x04;
			break;
		}
		card.ef = f;
		card.response[2] = (uint8_t)(f->size >> 8);
		card.response[3] = (uint8_t)f->size;
		memcpy(card.response + 4, c + 5, 2);
		card.response[6] = 4;
		card.response[11] = !f->invalid;
		card.response[12] = 2;
		card.response[13] = f->record != 0;
		card.response[14] = f->record;
		sw1 = 0x9f;
		sw2 = 15;
		break;
	}
	case 0xc0:
		len = c[4];
		assert(len <= sizeof(card.response));
		memcpy(out, card.response, len);
		break;
	case 0x20:
		assert(c[3] == 2 && n == 13);
		card.pin2_verifies++;
		card.pin2_open = card.pin2_tries && !memcmp(c + 5, "2222\xff\xff\xff\xff", 8);
		if (card.pin2_open)
			card.pin2_tries = 3;
		else if (card.pin2_tries)
			card.pin2_tries--;
		if (!card.pin2_open) {
			sw1 = 0x98;
			sw2 = card.pin2_tries ? 0x04 : 0x40;
		}
		break;
	case 0x04:
		assert(card.ef);
		if (card.ef->pin2 && !card.pin2_open) {
			sw1 = 0x98;
			sw2 = 0x04;
		} else if (card.ef->invalid) {
			sw1 = 0x98;
			sw2 = 0x10;
		}
		card.ef->invalid |= sw1 == 0x90;
		break;
	case 0x44:
		assert(card.ef);
		if (card.no_rehabilitation || (card.ef->pin2 && !card.pin2_open)) {
			sw1 = 0x98;
			sw2 = 0x04;
			break;
		}
		card.ef->invalid = false;
		card.rehabilitated++;
		break;
	case 0xb0:
	case 0xb2: {
		size_t from = c[1] == 0xb2 ? (c[2] - 1u) * c[4] : 0;
		assert(card.ef);
		if (card.ef->id == card.silent && (!card.bad_record || card.bad_record == c[2])) {
			sw1 = 0x6f; /* what layer 1 tells for no answer */
		} else if (card.ef->invalid) {
			sw1 = 0x98;
			sw2 = 0x10;
		} else if (from + c[4] > card.ef->size) {
			sw1 = 0x94;
			sw2 = 0x02;
		} else {
			len = c[4];
			memcpy(out, card.ef->data + from, len);
		}
		break;
	}
	case 0xd6:
	case 0xdc:
		if (card.ef->invalid) {
			sw1 = 0x98;
			sw2 = 0x10;
			break;
		}
		if (card.ef->pin2 && !card.pin2_open) {
			sw1 = 0x98;
			sw2 = 0x04;
			break;
		}
		assert(n == 5u + c[4]);
		if (!card.ef->own) {
			card.ef->own = malloc(card.ef->size);
			memcpy(card.ef->own, card.ef->data, card.ef->size);
			card.ef->data = card.ef->own;
		}
		assert((c[1] == 0xdc ? c[2] * card.ef->record : c[4]) <= card.ef->size);
		memcpy(card.ef->own + (c[1] == 0xdc ? (c[2] - 1) * card.ef->record : 0), c + 5, c[4]);
		card.updated = card.ef->id;
		card.updated_record = c[1] == 0xdc ? c[2] : 0;
		card.written_n = c[4];
		memcpy(card.written, c + 5, c[4]);
		card.updates++;
		break;
	default:
		sw1 = 0x6d;
	}
	if (card.lost == c[1]) {
		card.lost = 0;
		len = 0;
		sw1 = 0x6f;
		sw2 = 0;
	}
	out[len++] = sw1;
	out[len++] = sw2;
	return len;
}
