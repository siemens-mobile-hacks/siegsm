/* SPDX-License-Identifier: MIT */
/*
 * The TPU windows of layer 1, composed per frame (doc/hw/gsm-l1.md facts 11-16,
 * gsm-l1-rf.md facts 8-9, 16-18). Each part is the stock's sequence of events, with the telegram
 * slots of the bank published alongside.
 */
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_internal.h"

#define DEC(d) L1HW_TPU_DEC(d)
#define RF(s)  L1HW_TPU_RF(s)
#define TOUT(n) L1HW_TPU_TOUT(n)
#define ADC    L1HW_TPU_ADC

/* Group enables with the sync windows: the stock's (gsm-l1.md facts 15-16). */
#define TGER_RF_INIT    0x8000C00Au
#define TGER_RF_INIT_2  0x8000400Au
#define TGER_QUIET      0x80004000u
#define TGER_FCCH_PREP  0x8000C441u
#define TGER_FCCH_START 0x8000C003u
#define TGER_FCCH_HOLD  0x8000C001u
#define TGER_SCH        0x8000C003u

void l1_win_add(struct l1_win *w, uint16_t op, unsigned int group, uint16_t tick, uint32_t tr) {
	struct l1hw_tpu_event *e;

	if (w->n >= L1HW_TPU_MAX_EVENTS)
		return;
	e = &w->ev[w->n++];
	e->op = op;
	e->group = (uint8_t)group;
	e->tick = tick;
	e->triggers = tr;
	w->groups |= L1HW_TPU_GROUP(group);
}

static void win_reset(struct l1_win *w) {
	w->n = 0;
	w->groups = 0;
}

static void publish_tger(unsigned int bank, const struct l1_win *w, uint32_t tger) {
	l1hw_tpu_publish(bank, w->ev, w->n, tger);
}

void l1_publish(unsigned int bank, const struct l1_win *w) {
	publish_tger(bank, w, w->groups);
}

static struct l1_win win; /* the one being composed; interrupt context only */

struct l1_win *l1_win_begin(void) {
	win_reset(&win);
	return &win;
}

void l1_win_frame(struct l1_win *w) {
	L1_WIN_SET(w, L1_G_FRAME, 0x0001, DEC(L1HW_TPU_FRAME));
}

void l1_win_close(struct l1_win *w) {
	L1_WIN_SET(w, L1_G_CLOSE, 0x7FF8, TOUT(0));
}

/* The receive of a normal burst: the receiver on 0x0190 ticks (25 bits) before the burst, the
 * equaliser strobe 0x100 ticks after it. */
void l1_win_rx(struct l1_win *w) {
	L1_WIN_SET(w, L1_G_RX, 0x003C, RF(L1_SLOT_RX_CHANNEL));
	L1_WIN_SET(w, L1_G_RX, 0x00EA, RF(L1_SLOT_RX_GAIN));
	L1_WIN_SET(w, L1_G_RX, 0x01BE, DEC(L1HW_TPU_RXON));
	L1_WIN_SET(w, L1_G_RX, 0x0256, DEC(L1HW_TPU_EQON));
	L1_WIN_CLR(w, L1_G_RX, 0x075A, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, L1_G_RX, 0x075C, DEC(L1HW_TPU_RXOFF));
}

/* The serving cell's level, measured on its own in monitor mode. */
void l1_win_monitor(struct l1_win *w) {
	L1_WIN_SET(w, L1_G_MON, 0x1C52, RF(L1_SLOT_MON_CHANNEL));
	L1_WIN_SET(w, L1_G_MON, 0x1DA2, RF(L1_SLOT_MON_GAIN));
	L1_WIN_SET(w, L1_G_MON, 0x1E26, DEC(L1HW_TPU_RXON));
	L1_WIN_SET(w, L1_G_MON, 0x1EBE, DEC(L1HW_TPU_MONON));
	L1_WIN_CLR(w, L1_G_MON, 0x20CE, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, L1_G_MON, 0x20D0, DEC(L1HW_TPU_RXOFF));
}

/* Neighbour monitor k at one of the stock's three bases (the scan window's). */
static const uint16_t NB_BASE[L1_NB_PER_FRAME] = {0x0A10, 0x1000, 0x15F0};

void l1_win_neighbour(struct l1_win *w, unsigned int k) {
	uint16_t base = NB_BASE[k];

	L1_WIN_SET(w, L1_G_NB, base, RF(L1_SLOT_NB_CHANNEL + k));
	L1_WIN_SET(w, L1_G_NB, base + 0xAE, RF(L1_SLOT_NB_GAIN + k));
	L1_WIN_SET(w, L1_G_NB, base + 0x182, DEC(L1HW_TPU_RXON));
	L1_WIN_SET(w, L1_G_NB, base + 0x21A, DEC(L1HW_TPU_MONON));
	L1_WIN_CLR(w, L1_G_NB, base + 0x42A, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, L1_G_NB, base + 0x42C, DEC(L1HW_TPU_RXOFF));
}

#define TX(op, g, t, tr) l1_win_add(w, (op), (g), (uint16_t)((t) + ta), (tr))

/* The end of a transmit (T-EL71-IDLE): R4, the band pins, TXON, CODON, then decoder 22, T_OUT0
 * and R4 again. TXON's clear is the anchor: 0x13C6 after an access burst, 0x15A6 after a normal. */
static void tx_end(struct l1_win *w, unsigned int ta, uint16_t txoff) {
	TX(L1HW_TPU_CLEAR, L1_G_TX, txoff - 0x1Cu, RF(L1_SLOT_TX_R4));
	TX(L1HW_TPU_CLEAR, L1_G_TX, txoff - 0x1Au, TOUT(2) | TOUT(3));
	TX(L1HW_TPU_CLEAR, L1_G_TX, txoff, DEC(L1HW_TPU_TXOFF));
	TX(L1HW_TPU_CLEAR, L1_G_TX, txoff + 2u, DEC(L1HW_TPU_CODON_OFF));
	TX(L1HW_TPU_CLEAR, L1_G_TX, txoff + 4u, DEC(22) | TOUT(0) | RF(L1_SLOT_TX_R4));
}

/*
 * An uplink burst, access or normal: the window is the same, the DSP's words carry the content.
 * TXON at 0x0F34, CODON (the burst start) at 0x0FFE. The band switch pin is
 * T_OUT3 on DCS1800 and T_OUT2 on GSM900 (group 3 or 2), T_OUT8 the RF chip's band bit.
 * RF triggers 48 and 49 are the transmitter's ramp, in the RF control logic. The timing advance
 * moves everything by eight ticks a bit.
 *
 * The access burst's window ends at 0x13CA (T-EL71-IDLE 8.0877 s); a normal burst's runs to
 * 0x15AA (the stock's first SDCCH burst, 8.4107 s), the ramp's strobes moved to match.
 */
static void tx_events(struct l1_win *w, bool dcs1800, unsigned int ta, bool normal) {
	unsigned int band = dcs1800 ? 3u : 2u;
	uint32_t band_pin = dcs1800 ? TOUT(3) : TOUT(2);

	TX(L1HW_TPU_SET, L1_G_TX, 0x0EF4, RF(L1_SLOT_TX_CHANNEL));
	TX(L1HW_TPU_SET, L1_G_ADC, 0x0F2E, 0); /* the decoder code back to 0 */
	TX(L1HW_TPU_SET, L1_G_TX, 0x0F34, DEC(L1HW_TPU_TXON));
	TX(L1HW_TPU_SET, L1_G_TX, 0x0F8C, TOUT(0));
	TX(L1HW_TPU_SET, L1_G_ADC, 0x0FEC, ADC);
	TX(L1HW_TPU_SET, L1_G_TX, 0x0FFE, DEC(L1HW_TPU_CODON));
	TX(L1HW_TPU_SET, L1_G_TX, 0x1014, 0);
	if (dcs1800)
		TX(L1HW_TPU_CLEAR, L1_G_BAND, 0x102A, TOUT(8));
	else
		TX(L1HW_TPU_SET, L1_G_BAND, 0x1028, TOUT(8));
	TX(L1HW_TPU_CLEAR, L1_G_PA, 0x102C, DEC(22)); /* the stock's PA control strobe, group 20 */
	TX(L1HW_TPU_SET, L1_G_PA, 0x1066, RF(L1_SLOT_TX_POWER)); /* the stock's R3, 170 us after R1 */
	TX(L1HW_TPU_SET, L1_G_TX, 0x1076, 0x30);
	TX(L1HW_TPU_SET, band, 0x10C0, band_pin);
	if (normal) {
		TX(L1HW_TPU_SET, L1_G_ADC, 0x132A, ADC);
		TX(L1HW_TPU_SET, L1_G_ADC, 0x1334, 0);
		TX(L1HW_TPU_SET, L1_G_TX, 0x13F2, DEC(10)); /* the ramp strobe, decoder 10 */
		TX(L1HW_TPU_SET, L1_G_TX, 0x1552, 0x31);
		tx_end(w, ta, 0x15A6u);
	} else {
		TX(L1HW_TPU_SET, L1_G_TX, 0x1372, 0x31);
		tx_end(w, ta, 0x13C6u);
	}
}

/* Transmitting not allowed (gsm_l1.h): the requests that transmit are refused already; no TXON
 * either way. */
void l1_win_tx(struct l1_win *w, bool dcs1800, unsigned int timing_advance, bool normal) {
	if (!l1_tx_allowed)
		return;
	tx_events(w, dcs1800, (timing_advance & 0x3Fu) * 8u, normal);
}

/* ---- the sync windows (gsm-l1.md fact 15), as the gsm-sync test validated them ---- */

static void win_fcch(void) {
	struct l1_win *w = &win;

	win_reset(w);
	l1_win_frame(w);
	L1_WIN_CLR(w, 6, 0x0008, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, 6, 0x000A, DEC(L1HW_TPU_RXOFF));
	L1_WIN_SET(w, 1, 0x003C, RF(L1_SLOT_RX_CHANNEL));
	L1_WIN_SET(w, 1, 0x00EA, RF(L1_SLOT_RX_GAIN));
	L1_WIN_SET(w, 1, 0x01BE, DEC(L1HW_TPU_RXON));
	L1_WIN_SET(w, 1, 0x0256, DEC(L1HW_TPU_FCON));
	L1_WIN_CLR(w, 4, 0x1120, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, 4, 0x1122, DEC(L1HW_TPU_RXOFF));
	L1_WIN_CLR(w, 8, 0x2E6C, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, 8, 0x2E6E, DEC(L1HW_TPU_RXOFF));
	l1_win_close(w);
}

static void win_sch(void) {
	struct l1_win *w = &win;

	win_reset(w);
	l1_win_frame(w);
	l1_win_add(w, L1HW_TPU_ADVANCE, 10, 0, 0);
	L1_WIN_CLR(w, 6, 0x000A, DEC(L1HW_TPU_RX_CLEAR));
	L1_WIN_CLR(w, 1, 0x000C, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, 1, 0x000E, DEC(L1HW_TPU_RXOFF));
	L1_WIN_SET(w, 6, 0x0014, DEC(L1HW_TPU_SCON));
	L1_WIN_SET(w, 1, 0x003C, RF(L1_SLOT_RX_CHANNEL));
	L1_WIN_SET(w, 1, 0x00EA, RF(L1_SLOT_RX_GAIN));
	L1_WIN_SET(w, 1, 0x01BE, DEC(L1HW_TPU_RXON));
	L1_WIN_SET(w, 1, 0x0256, DEC(L1HW_TPU_SCON));
	L1_WIN_CLR(w, 6, 0x051A, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, 1, 0x075C, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, 1, 0x075E, DEC(L1HW_TPU_RXOFF));
	l1_win_add(w, L1HW_TPU_ADVANCE, 10, 0, 0);
	l1_win_close(w);
}

static void win_rf_init(void) {
	struct l1hw_rf_init_telegram init[L1HW_RF_INIT_TELEGRAMS];
	unsigned int n = l1hw_rf_init_telegrams(init);
	struct l1_win *w = &win;

	win_reset(w);
	l1_win_frame(w);
	L1_WIN_CLR(w, 3, 0x0004, DEC(L1HW_TPU_RX_CLEAR));
	L1_WIN_CLR(w, 3, 0x0190, TOUT(2) | TOUT(3));
	for (unsigned int i = 0; i < n; i++)
		L1_WIN_SET(w, 3, 0x07D0 + 0x64 * i, RF(i));
	l1_win_close(w);
}

/* Frame and the closing event only. */
static void win_idle(void) {
	struct l1_win *w = &win;

	win_reset(w);
	l1_win_frame(w);
	l1_win_close(w);
}

void l1_publish_idle(unsigned int bank) {
	win_idle();
	publish_tger(bank, &win, TGER_FCCH_HOLD);
}

void l1_publish_fcch(unsigned int bank, enum l1_fcch_step step) {
	win_fcch();
	switch (step) {
		case L1_FCCH_PREP:
			publish_tger(bank, &win, TGER_FCCH_PREP);
			break;
		case L1_FCCH_HOLD:
			publish_tger(bank, &win, TGER_FCCH_HOLD);
			break;
		default:
			publish_tger(bank, &win, TGER_FCCH_START);
			break;
	}
}

void l1_publish_sch(unsigned int bank) {
	win_sch();
	publish_tger(bank, &win, TGER_SCH);
}

void l1_publish_rf_init(unsigned int bank, bool first) {
	l1_slots_rf_init(bank);
	win_rf_init();
	publish_tger(bank, &win, first ? TGER_RF_INIT : TGER_RF_INIT_2);
}

void l1_publish_quiet(unsigned int bank) {
	win_idle();
	publish_tger(bank, &win, TGER_QUIET);
}

/* ---- telegram slots ---- */

static void slot_end(unsigned int bank) {
	l1hw_tpu_slot_disable(bank, L1_SLOT_RX_END);
}

/*
 * The scan's monitors and the search's windows take their channel's gain state (l1_agc.c), as the
 * stock's do: its scan starts each channel at the start-up gain and moves it after every
 * measurement, and the FCCH search runs at the state the scan left (T-S75-IDLE: R2 0x8F, then
 * 0x1A-0x1F and 0x2D on empty channels, 0x15 for the search). Camped, the receive window keeps the
 * state the search found; the camp's monitors stay at R2 0x2D, read as before the AGC: their
 * levels didn't follow the gain in the emulator, and moved by them the AGC drove the cell's gain
 * to either end (gsm-l1-rf.md fact 22). The S68 keeps its stock trace's fixed gains: R2 0x12 in
 * the receive window, 0x2D in the monitors, the start-up gain in the search and the scan
 * (board-s68.md fact 76).
 */
#define L1_MON_R2    0x2Du
#define L1_S68_RX_R2 0x12u

static uint32_t gain_telegram(struct gsm_l1_channel c, uint16_t *state) {
	*state = l1_agc_gain(c);
	return l1hw_rf_gain(*state);
}

void l1_slots_receive(unsigned int bank, struct gsm_l1_channel c, uint16_t state) {
	uint32_t r2 = !l1_agc_on() ? l1hw_rf_gain_r2(L1_S68_RX_R2) : l1hw_rf_gain(state);

	l1hw_tpu_slot(bank, L1_SLOT_RX_CHANNEL, l1hw_rf_receive(c.band, c.arfcn, L1HW_RF_MODE_RX), 3);
	l1hw_tpu_slot(bank, L1_SLOT_RX_GAIN, r2, 2);
	slot_end(bank);
}

uint16_t l1_slots_receive_sync(unsigned int bank, struct gsm_l1_channel c) {
	uint16_t state;

	l1hw_tpu_slot(bank, L1_SLOT_RX_CHANNEL, l1hw_rf_receive(c.band, c.arfcn, L1HW_RF_MODE_RX), 3);
	l1hw_tpu_slot(bank, L1_SLOT_RX_GAIN, gain_telegram(c, &state), 2);
	slot_end(bank);
	return state;
}

void l1_slots_monitor(unsigned int bank, struct gsm_l1_channel c) {
	l1hw_tpu_slot(bank, L1_SLOT_MON_CHANNEL, l1hw_rf_receive(c.band, c.arfcn, L1HW_RF_MODE_MONITOR), 3);
	l1hw_tpu_slot(bank, L1_SLOT_MON_GAIN, l1hw_rf_gain_r2(L1_MON_R2), 2);
	slot_end(bank);
}

/* The scan's monitors at the channel's state; the camp's neighbour monitors at 0x2D. */
uint16_t l1_slots_neighbour(unsigned int bank, unsigned int k, struct gsm_l1_channel c) {
	uint16_t state = 0;
	uint32_t r2 = l1.mode == L1_MODE_CAMP ? l1hw_rf_gain_r2(L1_MON_R2) : gain_telegram(c, &state);

	l1hw_tpu_slot(bank, L1_SLOT_NB_CHANNEL + k, l1hw_rf_receive(c.band, c.arfcn, L1HW_RF_MODE_MONITOR), 3);
	l1hw_tpu_slot(bank, L1_SLOT_NB_GAIN + k, r2, 2);
	slot_end(bank);
	return state;
}

void l1_slots_transmit(unsigned int bank, struct gsm_l1_channel c) {
	l1hw_tpu_slot(bank, L1_SLOT_TX_CHANNEL, l1hw_rf_transmit(c.band, c.arfcn), 3);
	l1hw_tpu_slot(bank, L1_SLOT_TX_POWER, l1hw_rf_transmit_aux(), l1hw_rf_transmit_aux_bytes());
	l1hw_tpu_slot_disable(bank, L1_SLOT_TX_R4);
}

/* The RF work-table slots 0-6 (0-7 on the S68), one telegram each (gsm-l1-rf.md fact 8). */
void l1_slots_rf_init(unsigned int bank) {
	struct l1hw_rf_init_telegram init[L1HW_RF_INIT_TELEGRAMS];
	unsigned int n = l1hw_rf_init_telegrams(init);

	for (unsigned int i = 0; i < n; i++)
		l1hw_tpu_slot(bank, L1_SLOT_RF_INIT + i, init[i].telegram, init[i].bytes);
	slot_end(bank);
}

/* The power scan's window: three monitors a frame (gsm-l1.md fact 16). */
void l1_publish_scan(unsigned int bank) {
	struct l1_win *w = l1_win_begin();

	l1_win_frame(w);
	for (unsigned int k = 0; k < L1_NB_PER_FRAME; k++)
		l1_win_neighbour(w, k);
	l1_win_close(w);
	l1_publish(bank, w);
}
