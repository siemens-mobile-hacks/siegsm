/* SPDX-License-Identifier: MIT */
/* The accepted PIN after a reset of the card: when platform/sim/card.c sends it again, and when
 * the user has to. Every VERIFY and UNBLOCK that reaches the card is counted. */
#include "fake_card.h"

static uint8_t resp[SIM_APDU_MAX + 2];

/* Returns SW1, or the error. */
static int command(uint8_t ins, uint8_t p2, const void *data, uint8_t n, bool out) {
	uint8_t cmd[SIM_APDU_MAX] = {0xa0, ins, 0, p2, n};

	if (data)
		memcpy(cmd + 5, data, n);
	int r = sim_apdu(cmd, out ? 5 : 5u + n, resp, sizeof(resp));
	return r < 0 ? r : resp[r - 2];
}

static int select_file(uint16_t id) {
	return command(0xa4, 0, (uint8_t[]){(uint8_t)(id >> 8), (uint8_t)id}, 2, false);
}

static int verify(const char *pin) { return command(0x20, 1, pin, 8, false); }
static int unblock(const char *both) { return command(0x2c, 0, both, 16, false); }
static int status(void) { return command(0xf2, 0, NULL, 22, true); }
static int read_imsi(void) { return command(0xb0, 0, NULL, 9, true); }

#define RIGHT "1234\xff\xff\xff\xff"
#define WRONG "9999\xff\xff\xff\xff"
#define NEW   "5678\xff\xff\xff\xff"

/* A card read as layer23 does it: the ICCID, the PIN, then the IMSI selected. */
static void begin(void) {
	struct sim_atr atr;

	sim_stop();
	card_insert(1);
	card.gone = true; /* forgets the last test's PIN */
	assert(sim_start(&atr) != 0);
	card.gone = false;
	assert(sim_start(&atr) == 0);
	(void)sim_take_pin_lost();
	assert(select_file(0x3f00) == 0x9f && select_file(0x2fe2) == 0x9f);
	assert(command(0xb0, 0, NULL, 10, true) == 0x90);
	assert(verify(RIGHT) == 0x90);
	assert(select_file(0x7f20) == 0x9f && select_file(0x6f07) == 0x9f);
	assert(read_imsi() == 0x90 && card.verifies == 1);
}

static void lose(uint8_t ins, unsigned times) {
	card.lose = ins;
	card.lose_times = times;
}

int main(void) {
	struct sim_atr atr;

	/* A lost answer: one replay, and the command's own answer. */
	begin();
	lose(0xb0, 1);
	assert(read_imsi() == 0x90);
	assert(card.verifies == 2 && card.file == 0x6f07 && card.dir == 0x7f20 && !sim_take_pin_lost());
	/* The same after a stop. */
	sim_stop();
	assert(sim_start(&atr) == 0 && card.verifies == 3 && read_imsi() == 0x90);

	/* A try was lost somewhere: the user decides about the others. */
	for (unsigned tries = 0; tries < 3; tries++) {
		begin();
		card.tries = tries;
		lose(0xb0, 1);
		assert(read_imsi() == 0x98 && card.verifies == 1 && card.tries == tries);
		assert(sim_take_pin_lost() && !sim_take_pin_lost());
		lose(0xb0, 1);
		assert(read_imsi() == 0x98 && card.verifies == 1);
	}

	/* The replay itself gets no answer: not a second one. */
	begin();
	sim_stop();
	lose(0x20, 1);
	(void)sim_start(&atr);
	assert(card.verifies == 2 && sim_take_pin_lost());
	assert(status() == 0x90 && card.verifies == 2);
	sim_stop();
	assert(sim_start(&atr) == 0 && read_imsi() == 0x98 && card.verifies == 2);

	/* It is refused: the same. */
	begin();
	memcpy(card.pin, NEW, 8);
	sim_stop();
	assert(sim_start(&atr) == 0 && card.verifies == 2 && card.tries == 2 && sim_take_pin_lost());
	lose(0xb0, 1);
	assert(read_imsi() == 0x98 && card.verifies == 2 && card.tries == 2);

	/* The user's VERIFY without an answer, wrong or odd, although an older PIN had passed. */
	for (unsigned i = 0; i < 3; i++) {
		begin();
		if (i == 0)
			lose(0x20, 1);
		card.odd_sw1 = i == 1 ? 0x6f : 0;
		int r = verify(i == 2 ? WRONG : RIGHT);
		assert(r == (i == 0 ? -ETIMEDOUT : i == 1 ? 0x6f : 0x98) && card.verifies == 2);
		card.odd_sw1 = 0;
		sim_stop();
		assert(sim_start(&atr) == 0 && status() == 0x90 && read_imsi() == 0x98);
		lose(0xf2, 1);
		assert(status() == 0x90 && card.verifies == 2);
	}

	/* An UNBLOCK without an answer: neither the PUK nor any PIN goes out again. */
	begin();
	card.tries = 0;
	lose(0x2c, 1);
	assert(unblock("12345678" NEW) == -ETIMEDOUT);
	sim_stop();
	assert(sim_start(&atr) == 0 && status() == 0x90 && resp[18] == 0x83);
	lose(0xf2, 1);
	assert(status() == 0x90 && card.unblocks == 1 && card.verifies == 1);

	/* Another card, and the card that was away. */
	begin();
	sim_stop();
	memset(card.iccid, 2, sizeof(card.iccid));
	assert(sim_start(&atr) == 0 && card.verifies == 1 && sim_take_pin_lost());
	begin();
	memset(card.iccid, 2, sizeof(card.iccid));
	lose(0xb0, 1);
	assert(read_imsi() == 0x98 && card.verifies == 1 && card.tries == 3 && sim_take_pin_lost());
	begin();
	sim_stop();
	card.gone = true;
	assert(sim_start(&atr) != 0 && sim_take_pin_lost());
	card.gone = false;
	assert(sim_start(&atr) == 0 && card.verifies == 1 && read_imsi() == 0x98);
	return 0;
}
