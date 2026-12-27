/* SPDX-License-Identifier: MIT */
/*
 * The SGOLD's windows and the DSP's set-up with each of its three transceivers (FW89's
 * doc/hw/gsm-l1-sgold.md, "The windows", "An uplink burst", "The DSP's words and commands"): events in
 * tick order, one telegram slot for each event that sends one, the stock's strobes, the amplifier's
 * enable and the antenna's switch only around a burst, and the commands in the stock's order.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "l1_internal.h"
#include "l1_modu_cal.h"
#include "l1_radio.h"

static const enum l1hw_rf_chip CHIPS[] = {L1HW_RF_HD155155, L1HW_RF_HD155165, L1HW_RF_PMB6270};
static enum l1hw_rf_chip chip;
static bool dummy; /* its stock's driver gives the number of dummy bits */
volatile bool l1_tx_allowed;

static struct l1hw_tpu_event ran[64];
static size_t ran_n;
static uint32_t written; /* slots with a telegram */

enum l1hw_rf_chip l1hw_rf_chip(void) { return chip; }
bool l1hw_rf_dummy_by_driver(void) { return dummy; }
uint32_t l1hw_rf_receive(uint8_t b, uint16_t n, unsigned int m) { (void)b, (void)n, (void)m; return 1; }
uint32_t l1hw_rf_transmit(uint8_t b, uint16_t n) { (void)b, (void)n; return 1; }
uint32_t l1hw_rf_second(uint8_t b, uint16_t n, bool t) { (void)b, (void)n, (void)t; return 1; }
uint32_t l1hw_rf_transmit_aux(void) { return 1; }
unsigned int l1hw_rf_transmit_aux_bytes(void) { return 1; }
uint32_t l1hw_rf_gain(uint8_t b, uint16_t g) { (void)b, (void)g; return 1; }
unsigned int l1hw_rf_gain_bytes(void) { return 2; }
uint32_t l1hw_rf_end(void) { return 1; }

void l1hw_tpu_slot(unsigned int bank, unsigned int slot, uint32_t telegram, unsigned int bytes) {
	(void)bank, (void)telegram, (void)bytes;
	assert(slot < 20u);
	written |= 1u << slot;
}
void l1hw_tpu_slot_disable(unsigned int bank, unsigned int slot) {
	l1hw_tpu_slot(bank, slot, 0, 0);
}
void l1hw_tpu_publish(unsigned int bank, const struct l1hw_tpu_event *events, size_t n, uint32_t tger) {
	(void)bank, (void)tger;
	assert(n <= 64);
	memcpy(ran, events, n * sizeof(*events));
	ran_n = n;
}

#define FRAME_END 0x7FF8 /* the event every window's program closes with */

/* The tick of the only event with this operation and these triggers, or -1. */
static int at(uint16_t op, uint32_t triggers) {
	int tick = -1;

	for (size_t i = 0; i < ran_n; i++) {
		if (ran[i].op != op || ran[i].triggers != triggers || ran[i].tick == FRAME_END)
			continue;
		assert(tick < 0);
		tick = ran[i].tick;
	}
	return tick;
}

static bool ticks_has(uint16_t op, uint32_t triggers, unsigned int tick) {
	for (size_t i = 0; i < ran_n; i++)
		if (ran[i].op == op && ran[i].triggers == triggers && ran[i].tick == tick)
			return true;
	return false;
}

static void in_order(void) {
	uint16_t last = 0;

	for (size_t i = 0; i < ran_n; i++) {
		if (ran[i].op == L1HW_TPU_ADVANCE)
			continue;
		assert(ran[i].tick >= last);
		last = ran[i].tick;
	}
}

static void check_receive(void) {
	static const uint16_t CHANNEL[] = {0x1B4, 0x1D2, 0x1F0}, GAIN[] = {0x130, 0x0EC, 0x0CE};
	struct l1_win *w = l1_win_begin();
	unsigned int i = (unsigned int)(chip - CHIPS[0]);

	written = 0;
	l1_slots_receive(0, (struct gsm_l1_channel){.arfcn = 1}, 0);
	l1_win_frame(w);
	l1_win_rx(w);
	l1_win_close(w);
	l1_publish(0, w);
	in_order();
	const struct l1_radio_lead *lead = l1_radio_lead(L1_USE_RX);
	assert(lead->channel == CHANNEL[i] && lead->gain == GAIN[i]);
	assert(!(written & 1u << L1_SLOT_RX_SECOND) == !lead->second);
	for (size_t e = 0; e < ran_n; e++)
		for (unsigned int s = 0; s < 20u; s++)
			if (ran[e].triggers == L1HW_TPU_RF(s))
				assert(written & 1u << s);
}

/* The three neighbour monitors of a frame: the ticks of the stocks' own programs. */
static void check_neighbours(void) {
	static const uint16_t CHANNEL[] = {0xAC6, 0xADC, 0xA8A}, SECOND[] = {0xB14, 0, 0xAA0},
	                      GAIN[] = {0xB4A, 0xBC2, 0xBAC}, ON[] = {0xB5E, 0xB60, 0xB5E};
	struct l1_win *w = l1_win_begin();
	unsigned int i = (unsigned int)(chip - CHIPS[0]);

	l1_win_frame(w);
	for (unsigned int k = 0; k < L1_NB_PER_FRAME; k++)
		l1_win_neighbour(w, k);
	l1_win_close(w);
	l1_publish(0, w);
	in_order();
	for (unsigned int k = 0, from = 0; k < L1_NB_PER_FRAME; k++, from += 0x5F0) {
		int second = at(L1HW_TPU_SET, L1HW_TPU_RF(L1_SLOT_SCAN_SECOND(k)));

		assert(at(L1HW_TPU_SET, L1HW_TPU_RF(L1_SLOT_SCAN_CHANNEL(k))) == (int)(CHANNEL[i] + from));
		assert(second == (SECOND[i] ? (int)(SECOND[i] + from) : -1));
		assert(at(L1HW_TPU_SET, L1HW_TPU_RF(L1_SLOT_SCAN_GAIN(k))) == (int)(GAIN[i] + from));
		assert(ticks_has(L1HW_TPU_SET, L1HW_TPU_DEC(L1HW_TPU_RXON), ON[i] + from));
		assert(ticks_has(L1HW_TPU_SET, L1HW_TPU_DEC(L1HW_TPU_MONON), 0xC7A + from));
		assert(ticks_has(L1HW_TPU_CLEAR, L1HW_TPU_DEC(L1HW_TPU_RX_CLEAR) | L1HW_TPU_RF(L1_SLOT_RX_END), 0xE8A + from));
		assert(ticks_has(L1HW_TPU_CLEAR, L1HW_TPU_DEC(L1HW_TPU_RXOFF), 0xE8C + from));
	}
}

/* The packet channel's interference measurement: four timeslots without a gap, the last a little longer. */
static void check_interference(void) {
	struct l1_win *w = l1_win_begin();

	l1_win_frame(w);
	l1_win_interference(w);
	l1_win_close(w);
	l1_publish(0, w);
	in_order();
	for (unsigned int i = 0; i < 4u; i++) {
		static const uint16_t END[] = {0x468, 0x94A, 0xE2C, 0x1314};
		uint32_t end = L1HW_TPU_DEC(L1HW_TPU_RX_CLEAR) | L1HW_TPU_RF(L1_SLOT_RX_END);

		assert(ticks_has(L1HW_TPU_SET, L1HW_TPU_DEC(L1HW_TPU_MONON), 0x256 + 0x4E2 * i));
		assert(ticks_has(L1HW_TPU_CLEAR, end, END[i]));
	}
}

static bool more_dummies(void) { return dummy && chip == L1HW_RF_HD155155; }

static void check_transmit(bool high_band, bool normal) {
	struct l1_win *w = l1_win_begin();
	uint32_t antenna = high_band ? L1HW_TPU_TOUT(3) : L1HW_TPU_TOUT(2);
	uint32_t other = high_band ? L1HW_TPU_TOUT(2) : L1HW_TPU_TOUT(3);
	int later = normal ? 0x1E0 : 0;

	written = 0;
	l1_slots_transmit(0, (struct gsm_l1_channel){.arfcn = 1});
	l1_win_frame(w);
	l1_win_tx(w, high_band, 0, normal);
	l1_win_close(w);
	l1_publish(0, w);
	in_order();
	int txon = at(L1HW_TPU_SET, L1HW_TPU_DEC(L1HW_TPU_TXON)), amplifier = at(L1HW_TPU_SET, L1HW_TPU_TOUT(0));
	int up = at(L1HW_TPU_SET, 0x30), down = at(chip == L1HW_RF_PMB6270 ? L1HW_TPU_SET : L1HW_TPU_CLEAR, 0x31);
	int off = at(L1HW_TPU_CLEAR, L1HW_TPU_TOUT(0) | L1HW_TPU_TOUT(2) | L1HW_TPU_TOUT(3));

	/* A burst starts at the same tick: 23 dummy bits more, the modulator 23 bits of 8 ticks earlier. */
	int modulator = at(L1HW_TPU_SET, L1HW_TPU_DEC(L1HW_TPU_CODON));
	assert(modulator == (chip == L1HW_RF_PMB6270 ? 0xFE0 : more_dummies() ? 0x1002 - 23 * 8 : 0x1002));
	assert(up == (chip == L1HW_RF_PMB6270 ? 0x107E : 0x107A) && down - up == 0x2F8 + later);
	assert(txon >= 0 && txon < up && amplifier >= 0 && amplifier < up && off - down == (chip == L1HW_RF_PMB6270 ? 0x3E : 0x4A));
	assert(at(L1HW_TPU_SET, antenna) > amplifier && at(L1HW_TPU_SET, antenna) < down);
	assert(at(L1HW_TPU_SET, other) < 0);
	assert(written & 1u << L1_SLOT_TX_CHANNEL && written & 1u << L1_SLOT_TX_AUX);
	assert(!(written & 1u << L1_SLOT_TX_SECOND) == (chip != L1HW_RF_PMB6270));
}

static uint16_t sent[16], params_of[16][8];
static unsigned int sent_n;

int l1_dsp_cmd(uint16_t id, const uint16_t *params, size_t n) {
	assert(sent_n < 16u && n <= 8u);
	memcpy(params_of[sent_n], params ? params : (const uint16_t[]){0}, n * sizeof(uint16_t));
	sent[sent_n++] = id;
	return 0;
}
int l1_dsp_profiles(void) {
	return 0;
}

static void check_setup(void) {
	static const uint16_t HITACHI[] = {L1_CMD_MODU_INIT, 12, L1_CMD_IQ_SWAP_1, L1_CMD_IQ_SWAP_2,
	        L1_CMD_MODU_INIT, L1_CMD_IDLE};
	static const uint16_t PMB[] = {L1_CMD_MODU_INIT, 12, 33, L1_CMD_IDLE, 32, L1_CMD_IDLE,
	        L1_CMD_IQ_SWAP_1, L1_CMD_IQ_SWAP_2, L1_CMD_MODU_INIT, L1_CMD_IDLE};
	static const uint8_t modu[L1_MODU_SIZE] = {0};
	bool pmb = chip == L1HW_RF_PMB6270;
	unsigned int n = pmb ? 10 : 6;

	sent_n = 0;
	assert(l1_dsp_chip_setup(modu) == 0 && sent_n == n);
	assert(!memcmp(sent, pmb ? PMB : HITACHI, n * sizeof(uint16_t)));
	assert(params_of[0][5] == (dummy ? 0 : 0x15) && params_of[n - 2u][5] == (more_dummies() ? 0x15 + 23 : 0x15));
	assert(params_of[1][1] == (pmb ? 0x0333 : 0x0599) && params_of[1][3] == (pmb ? 0x18 : 0x10));
}

static void print(const char *what) {
	printf("%s", what);
	for (size_t i = 0; i < ran_n; i++)
		if (ran[i].op != L1HW_TPU_ADVANCE)
			printf(" %u:%u:%X", ran[i].op, ran[i].tick, (unsigned)ran[i].triggers);
	printf("\n");
}

static void neighbours(struct l1_win *w) {
	for (unsigned int k = 0; k < L1_NB_PER_FRAME; k++)
		l1_win_neighbour(w, k);
}

static void run(const char *what, void (*fill)(struct l1_win *w)) {
	struct l1_win *w = l1_win_begin();

	l1_win_frame(w);
	fill(w);
	l1_win_close(w);
	l1_publish(0, w);
	print(what);
}

/* CHIP DUMMY: this layer 1's events, for FW89's comparison with the stocks' programs. */
static void print_all(void) {
	static const char *const NAMES[] = {"access", "access", "normal", "normal"};

	for (unsigned int k = 0; k < 4u; k++) {
		check_transmit(k & 1u, k & 2u);
		print(NAMES[k]);
	}
	run("neighbours", neighbours);
	run("interference", l1_win_interference);
}

int main(int argc, char **argv) {
	l1_tx_allowed = true;
	if (argc == 3) {
		chip = CHIPS[atoi(argv[1])];
		dummy = atoi(argv[2]);
		print_all();
		return 0;
	}
	for (unsigned int i = 0; i < 6; i++) {
		chip = CHIPS[i / 2u];
		dummy = i % 2u;
		check_receive();
		check_neighbours();
		check_interference();
		for (unsigned int k = 0; k < 4u; k++)
			check_transmit(k & 1u, k & 2u);
		check_setup();
	}
	return 0;
}
