/* SPDX-License-Identifier: MIT */
/* A SIM on the line (siegsm/port/simhw.h), byte by byte, which counts the PIN commands it gets. */
#pragma once

#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include <siegsm/port/log.h>
#include <siegsm/port/os.h>
#include <siegsm/port/simhw.h>
#include <siegsm/sim.h>

static struct {
	uint8_t pin[8], puk[8], pin2[8], puk2[8], iccid[10];
	unsigned tries, puk_tries, tries2, puk2_tries;
	bool pin_off;        /* CHV1 disabled */
	bool gone;           /* no ATR */
	uint8_t gone_after;  /* gone as soon as it took this command */
	uint8_t lose;        /* this command's status is lost, */
	unsigned lose_times; /* so often */
	uint8_t odd_sw1;     /* the PIN commands' status word instead of a verdict */
	unsigned verifies, unblocks, starts;
	unsigned codes;      /* CHANGE, DISABLE, ENABLE CHV, and UNBLOCK CHV2 */
	unsigned verifies2;  /* CHV2 */
	bool open2, adn_invalid;
	bool open;           /* CHV1 passed since the reset */
	uint16_t file, dir;
	uint8_t in[5 + 255], out[260];
	unsigned in_len, out_len, out_pos;
} card;

static void card_insert(uint8_t number) {
	memset(&card, 0, sizeof(card));
	memcpy(card.pin, "1234\xff\xff\xff\xff", 8);
	memcpy(card.puk, "12345678", 8);
	memcpy(card.pin2, "2222\xff\xff\xff\xff", 8);
	memcpy(card.puk2, "87654321", 8);
	memset(card.iccid, number, sizeof(card.iccid));
	card.tries = card.tries2 = 3;
	card.puk_tries = card.puk2_tries = 10;
}

static void card_say(const void *data, unsigned n, uint8_t sw1, uint8_t sw2) {
	memcpy(card.out + card.out_len, data, n);
	card.out_len += n;
	card.out[card.out_len++] = sw1;
	card.out[card.out_len++] = sw2;
}

static void card_counters(uint8_t *response) {
	response[13] = card.pin_off ? 0x80 : 0;
	response[18] = 0x80 | card.tries;
	response[19] = 0x80 | card.puk_tries;
	response[20] = 0x80 | card.tries2;
	response[21] = 0x80 | card.puk2_tries;
}

/* A code against the one it must be: the verdict, and one of the tries. */
static bool card_judge(const uint8_t *code, const uint8_t *right, unsigned *tries, unsigned most) {
	bool ok = *tries && !memcmp(code, right, 8);

	if (*tries)
		*tries = ok ? most : *tries - 1;
	card_say("", 0, ok ? 0x90 : 0x98, ok ? 0 : *tries ? 0x04 : 0x40);
	return ok;
}

static void card_run(void) {
	static uint8_t response[22];
	const uint8_t *c = card.in;
	static const uint8_t imsi[9] = {8, 0x09, 0x10, 0x10}, blank[255];
	bool pin_command = c[1] == 0x20 || c[1] == 0x24 || c[1] == 0x26 || c[1] == 0x28 || c[1] == 0x2c;
	bool chv2 = c[3] == 2;

	if (c[1] == 0xa4) {
		uint16_t id = (uint16_t)(c[5] << 8 | c[6]);
		bool dir = c[5] == 0x3f || c[5] == 0x7f;

		if (!dir && id != 0x2fe2 && id != 0x6f07 && id != 0x6f7e && id != 0x6f3a) {
			card_say("", 0, 0x94, 0x04);
			return;
		}
		memset(response, 0, sizeof(response));
		card.file = dir ? 0 : id;
		if (dir)
			card.dir = id;
		response[3] = id == 0x2fe2 ? 10 : id == 0x6f07 ? 9 : 11;
		response[4] = c[5];
		response[5] = c[6];
		response[6] = c[5] == 0x3f ? 1 : dir ? 2 : 4;
		if (!dir) {
			response[11] = !card.adn_invalid;
			response[12] = 2;
		}
		card_counters(response);
		card_say("", 0, 0x9f, dir ? 22 : 15);
	} else if (c[1] == 0xf2) {
		memset(response, 0, sizeof(response));
		response[4] = (uint8_t)(card.dir >> 8);
		response[5] = (uint8_t)card.dir;
		response[6] = card.dir == 0x3f00 ? 1 : 2;
		card_counters(response);
		card_say(response, c[4], 0x90, 0);
	} else if (c[1] == 0xc0) {
		card_say(response, c[4], 0x90, 0);
	} else if (c[1] == 0xb0) {
		if (card.file != 0x2fe2 && !card.open)
			card_say("", 0, 0x98, 0x04);
		else
			card_say(card.file == 0x2fe2 ? card.iccid : card.file == 0x6f07 ? imsi : blank, c[4],
			         0x90, 0);
	} else if (c[1] == 0x20 && chv2) {
		card.verifies2++;
		card.open2 = card_judge(c + 5, card.pin2, &card.tries2, 3);
	} else if (c[1] == 0x04 || c[1] == 0x44) {
		assert(card.file == 0x6f3a);
		card_say("", 0, card.open2 ? 0x90 : 0x98, card.open2 ? 0 : 0x04);
		if (card.open2)
			card.adn_invalid = c[1] == 0x04;
	} else if (c[1] == 0x20) {
		card.verifies++;
		card.open = card_judge(c + 5, card.pin, &card.tries, 3);
	} else if (c[1] == 0x24) {
		card.codes++;
		if (!chv2 && card.pin_off)
			card_say("", 0, 0x98, 0x08);
		else if (card_judge(c + 5, chv2 ? card.pin2 : card.pin, chv2 ? &card.tries2 : &card.tries, 3))
			memcpy(chv2 ? card.pin2 : card.pin, c + 13, 8);
	} else if (c[1] == 0x26 || c[1] == 0x28) {
		card.codes++;
		if (card.pin_off == (c[1] == 0x26))
			card_say("", 0, 0x98, 0x08);
		else if (card_judge(c + 5, card.pin, &card.tries, 3))
			card.pin_off = c[1] == 0x26;
	} else if (c[1] == 0x2c && chv2) {
		card.codes++;
		if (card_judge(c + 5, card.puk2, &card.puk2_tries, 10)) {
			memcpy(card.pin2, c + 13, 8);
			card.tries2 = 3;
		}
	} else if (c[1] == 0x2c) {
		card.unblocks++;
		if (card_judge(c + 5, card.puk, &card.puk_tries, 10)) {
			memcpy(card.pin, c + 13, 8);
			card.tries = 3;
			card.open = true;
			card.pin_off = false;
		}
	} else if (c[1] == 0xd6) {
		card_say("", 0, card.open ? 0x90 : 0x98, card.open ? 0 : 0x04);
	} else {
		card_say("", 0, 0x6d, 0);
	}
	if (pin_command && card.odd_sw1) {
		card.out[card.out_len - 2] = card.odd_sw1;
		card.out[card.out_len - 1] = 0;
	}
	if (card.lose_times && card.lose == c[1]) {
		card.lose_times--;
		card.out_len = card.out_pos;
	}
	if (card.gone_after && card.gone_after == c[1]) {
		card.gone_after = 0;
		card.gone = true;
	}
}

int simhw_activate(void) {
	static const uint8_t atr[] = {0x3b, 0x00};

	card.starts++;
	card.open = card.pin_off;
	card.open2 = false;
	card.dir = 0x3f00;
	card.file = 0;
	card.in_len = card.out_pos = card.out_len = 0;
	if (!card.gone) {
		memcpy(card.out, atr, sizeof(atr));
		card.out_len = sizeof(atr);
	}
	return 0;
}

int simhw_send(uint8_t byte, uint32_t timeout_us, bool answered) {
	(void)timeout_us;
	(void)answered;
	if (card.gone)
		return 0;
	if (!card.in_len)
		card.out_pos = card.out_len = 0;
	card.in[card.in_len++] = byte;
	bool takes = card.in[1] == 0xa4 || card.in[1] == 0x20 || card.in[1] == 0x24 || card.in[1] == 0x26 ||
	             card.in[1] == 0x28 || card.in[1] == 0x2c || card.in[1] == 0xd6;
	if (card.in_len == 5 && takes)
		card.out[card.out_len++] = card.in[1];
	if (card.in_len == 5 && !takes && (card.in[1] == 0xb0 || card.in[1] == 0xf2 || card.in[1] == 0xc0) &&
	    (card.in[1] != 0xb0 || card.file == 0x2fe2 || card.open))
		card.out[card.out_len++] = card.in[1];
	if (card.in_len >= 5 && card.in_len == 5u + (takes ? card.in[4] : 0)) {
		card_run();
		card.in_len = 0;
	}
	return 0;
}

static uint64_t now_us;

int simhw_receive(uint8_t *byte, uint32_t timeout_us) {
	if (card.gone || card.out_pos == card.out_len) {
		now_us += timeout_us;
		return -ETIMEDOUT;
	}
	*byte = card.out[card.out_pos++];
	return 0;
}

void simhw_rate(enum simhw_rate r) { (void)r; }
unsigned int simhw_rate_clocks(enum simhw_rate r) { (void)r; return 372; }
unsigned int simhw_etu_us(void) { return 115; }
void simhw_diag(struct simhw_diag *d) { *d = (struct simhw_diag){0}; }
void simhw_counters(struct simhw_counters *c) { *c = (struct simhw_counters){0}; }
unsigned int simhw_parity_errors(void) { return 0; }
uint32_t simhw_stat(void) { return 0; }
uint32_t simhw_ris(void) { return 0; }
void simhw_init(void) {}
void simhw_off(void) {}
void simhw_clock_stop(bool high) { (void)high; abort(); }
void simhw_clock_start(void) { abort(); }
void simhw_inverse(bool inverse) { (void)inverse; }
void simhw_error_signal(bool on) { (void)on; }
void siegsm_mutex_init(siegsm_mutex_t *m) { (void)m; }
void siegsm_mutex_lock(siegsm_mutex_t *m) { (void)m; }
void siegsm_mutex_unlock(siegsm_mutex_t *m) { (void)m; }
siegsm_irqstate_t siegsm_irq_save(void) { return 0; }
void siegsm_irq_restore(siegsm_irqstate_t s) { (void)s; }
uint64_t siegsm_time_us(void) { return now_us; }
void siegsm_msleep(uint32_t ms) { now_us += ms * 1000u; }
void siegsm_log(enum siegsm_log_level l, const char *fmt, ...) { (void)l; (void)fmt; }
void l1hw_cpu_request(enum l1hw_cpu_client c, enum l1hw_cpu_level l) { (void)c; (void)l; }
