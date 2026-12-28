/* SPDX-License-Identifier: MIT */
/*
 * The TPU windows of layer 1, composed per frame (doc/hw/gsm-l1.md facts 11-16,
 * gsm-l1-rf.md facts 8-9, 16-18). Each part is the stock's sequence of events, with the telegram
 * slots of the bank published alongside.
 */
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_internal.h"
#include "l1_radio.h"

#define DEC(d) L1HW_TPU_DEC(d)
#define RF(s)  L1HW_TPU_RF(s)
#define TOUT(n) L1HW_TPU_TOUT(n)

/* Group enables with the sync windows: the stock's (gsm-l1.md facts 15-16). */
#define TGER_RF_INIT    0x8000C00Au
#define TGER_RF_INIT_2  0x8000400Au
#define TGER_QUIET      0x80004000u
#define TGER_FCCH_PREP  0x8000C041u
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

void l1_win_sorted(struct l1_win *w, unsigned int from, uint16_t op, unsigned int group, uint16_t tick,
        uint32_t tr) {
	unsigned int i = w->n;

	l1_win_add(w, op, group, tick, tr);
	if (w->n == i)
		return;
	struct l1hw_tpu_event e = w->ev[i];

	for (; i > from && w->ev[i - 1].tick > tick; i--)
		w->ev[i] = w->ev[i - 1];
	w->ev[i] = e;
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

/* The window's telegrams ahead of the strobe, the receiver on, the strobe. */
static void win_open(struct l1_win *w, unsigned int group, uint16_t tick, uint32_t strobe,
        enum l1_radio_use use, struct l1_radio_slots s) {
	const struct l1_radio_lead *lead = l1_radio_lead(use);
	unsigned int from = w->n;

	l1_win_sorted(w, from, L1HW_TPU_SET, group, tick - lead->channel, RF(s.channel));
	if (lead->second)
		l1_win_sorted(w, from, L1HW_TPU_SET, group, tick - lead->second, RF(s.second));
	l1_win_sorted(w, from, L1HW_TPU_SET, group, tick - lead->gain, RF(s.gain));
	l1_win_sorted(w, from, L1HW_TPU_SET, group, tick - lead->rxon, DEC(L1HW_TPU_RXON));
	l1_win_sorted(w, from, L1HW_TPU_SET, group, tick, DEC(strobe));
}

static void win_end(struct l1_win *w, unsigned int group, uint16_t tick) {
	L1_WIN_CLR(w, group, tick, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, group, tick + 2u, DEC(L1HW_TPU_RXOFF));
}

#define SLOTS_RX  ((struct l1_radio_slots){L1_SLOT_RX_CHANNEL, L1_SLOT_RX_SECOND, L1_SLOT_RX_GAIN})
#define SLOTS_MON ((struct l1_radio_slots){L1_SLOT_MON_CHANNEL, L1_SLOT_MON_SECOND, L1_SLOT_MON_GAIN})
#define SLOTS_SCAN(k) \
	((struct l1_radio_slots){L1_SLOT_SCAN_CHANNEL(k), L1_SLOT_SCAN_SECOND(k), L1_SLOT_SCAN_GAIN(k)})

#define STROBE 0x0256u /* the receive's and the search's */

void l1_win_rx(struct l1_win *w) {
	win_open(w, L1_G_RX, STROBE, L1HW_TPU_EQON, L1_USE_RX, SLOTS_RX);
	win_end(w, L1_G_RX, 0x075A);
}

/* The serving cell's level, measured on its own in monitor mode. */
void l1_win_monitor(struct l1_win *w) {
	win_open(w, L1_G_MON, 0x1EBE, L1HW_TPU_MONON, L1_USE_SERVING, SLOTS_MON);
	win_end(w, L1_G_MON, 0x20CE);
}

/* EL71 A0CBA324, A0CB9F28: no gap between the timeslots, so the synthesiser keeps its telegrams' slots. */
void l1_win_interference(struct l1_win *w) {
	for (unsigned int i = 0; i < 4u; i++) {
		uint16_t tick = (uint16_t)(STROBE + 1250u * i);

		win_open(w, L1_G_MON, tick, L1HW_TPU_MONON, L1_USE_MONITOR, SLOTS_MON);
		win_end(w, L1_G_MON, (uint16_t)(tick + (i < 3u ? 0x212u : L1_INTERFERENCE_LAST)));
	}
}

static void win_scan(struct l1_win *w, unsigned int group, unsigned int k, uint16_t tick) {
	win_open(w, group, tick, L1HW_TPU_MONON, L1_USE_MONITOR, SLOTS_SCAN(k));
	win_end(w, group, tick + 0x210u);
}

void l1_win_neighbour(struct l1_win *w, unsigned int k) {
	static const uint16_t tick[L1_NB_PER_FRAME] = {L1_NB_STROBES};

	win_scan(w, L1_G_NB, k, tick[k]);
}

/* Transmitting not allowed (gsm_l1.h): the requests that transmit are refused already; no TXON
 * either way. The timing advance is an ADVANCE event of eight ticks a bit earlier ahead of the
 * burst and one of 0 after it (gsm-l1.md fact 29). */
void l1_win_tx(struct l1_win *w, bool high_band, unsigned int timing_advance, bool normal) {
	uint16_t earlier = (uint16_t)((0u - (timing_advance & 0x3Fu) * 8u) & 0x7FFFu);

	if (!l1_tx_allowed)
		return;
	const unsigned int n = w->n;
	const uint32_t groups = w->groups;

	l1_win_add(w, L1HW_TPU_ADVANCE, L1_G_TX, earlier, 0);
	l1_radio_tx_events(w, high_band, normal);
	l1_win_add(w, L1HW_TPU_ADVANCE, L1_G_TX, 0, 0);
	/* Without room for the burst's end and the window's closing event, no burst at all. */
	if (w->n >= L1HW_TPU_MAX_EVENTS) {
		w->n = n;
		w->groups = groups;
	}
}

/* ---- the sync windows (gsm-l1.md fact 15), as the gsm-sync test validated them ---- */

static void win_fcch(void) {
	struct l1_win *w = &win;

	win_reset(w);
	l1_win_frame(w);
	win_end(w, 6, 0x0008);
	win_open(w, 1, STROBE, L1HW_TPU_FCON, L1_USE_SYNC, SLOTS_RX);
	win_end(w, 4, 0x1120);
	win_end(w, 8, 0x2E6C);
	l1_win_close(w);
}

static void win_sch(void) {
	struct l1_win *w = &win;

	win_reset(w);
	l1_win_frame(w);
	l1_win_add(w, L1HW_TPU_ADVANCE, 10, 0, 0);
	L1_WIN_CLR(w, 6, 0x000A, DEC(L1HW_TPU_RX_CLEAR));
	win_end(w, 1, 0x000C);
	L1_WIN_SET(w, 6, 0x0014, DEC(L1HW_TPU_SCON));
	win_open(w, 1, STROBE, L1HW_TPU_SCON, L1_USE_SYNC, SLOTS_RX);
	L1_WIN_CLR(w, 6, 0x051A, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	win_end(w, 1, 0x075C);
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
	for (unsigned int i = 0, at = 0; i < n; i++, at++) {
		at += init[i].gap;
		l1_win_add(w, l1_radio_init_op(), 3, (uint16_t)(0x07D0u + 0x64u * at), RF(L1_SLOT_RF_INIT + i));
	}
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

/* EL71 A0A73C9A: the search window alone, open until its far end in the longer frame. */
void l1_publish_neighbour_fcch(unsigned int bank) {
	struct l1_win *w = l1_win_begin();

	l1_win_frame(w);
	win_open(w, 1, STROBE, L1HW_TPU_FCON, L1_USE_SYNC, SLOTS_RX);
	win_end(w, 8, 0x2E6C);
	l1_win_close(w);
	l1_publish(bank, w);
}

/* EL71 A0A73CFC: the SCH window's own events, moved to the burst by the first ADVANCE. */
void l1_publish_neighbour_sch(unsigned int bank, uint16_t at) {
	struct l1_win *w = l1_win_begin();

	l1_win_frame(w);
	l1_win_add(w, L1HW_TPU_ADVANCE, 10, at, 0);
	win_end(w, 1, 0x000C);
	win_open(w, 1, STROBE, L1HW_TPU_SCON, L1_USE_SYNC, SLOTS_RX);
	win_end(w, 1, 0x075C);
	l1_win_add(w, L1HW_TPU_ADVANCE, 10, 0, 0);
	l1_win_close(w);
	l1_publish(bank, w);
}

void l1_publish_rf_init(unsigned int bank, bool first) {
	l1_slots_rf_init(bank);
	win_rf_init();
	publish_tger(bank, &win, first ? TGER_RF_INIT : TGER_RF_INIT_2);
	l1.rf_init_sent = true;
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
 * Every window takes its channel's gain state (l1_agc.c), as the stock's do: its scan starts each
 * channel at the start-up gain and moves it after every measurement, the FCCH search runs at the
 * state the scan left (T-S75-IDLE: R2 0x8F, then 0x1A-0x1F and 0x2D on empty channels, 0x15 for the
 * search), and the camp's bursts and monitors move it on (gsm-l1-rf.md fact 54).
 */
static void slots_write(unsigned int bank, struct l1_radio_slots s, struct gsm_l1_channel c,
        unsigned int mode, enum l1_radio_use use, uint16_t state) {
	l1_radio_tune(bank, s, c, mode);
	l1_radio_gain(bank, s.gain, use, c.band, state);
	slot_end(bank);
}

void l1_slots_receive(unsigned int bank, struct gsm_l1_channel c, uint16_t state) {
	slots_write(bank, SLOTS_RX, c, L1HW_RF_MODE_RX, L1_USE_RX, state);
}

uint16_t l1_slots_receive_sync(unsigned int bank, struct gsm_l1_channel c) {
	uint16_t state = l1_agc_gain(c);

	slots_write(bank, SLOTS_RX, c, L1HW_RF_MODE_RX, L1_USE_SYNC, state);
	return state;
}

uint16_t l1_slots_monitor(unsigned int bank, struct gsm_l1_channel c) {
	uint16_t state = l1_agc_gain(c);

	slots_write(bank, SLOTS_MON, c, L1_MODE_SERVING, L1_USE_SERVING, state);
	return state;
}

void l1_slots_monitor_at(unsigned int bank, struct gsm_l1_channel c, uint16_t state) {
	slots_write(bank, SLOTS_MON, c, L1_MODE_SERVING, L1_USE_SYNC, state);
}

uint16_t l1_slots_neighbour(unsigned int bank, unsigned int k, struct gsm_l1_channel c) {
	uint16_t state = l1_agc_gain(c);

	slots_write(bank, SLOTS_SCAN(k), c, L1_MODE_MONITOR, L1_USE_MONITOR, state);
	return state;
}

void l1_slots_transmit(unsigned int bank, struct gsm_l1_channel c) {
	l1_radio_tx_slots(bank, c);
}

/* The RF work-table slots 0-6 (0-7 on the S68, 0-18 on the Bright), one telegram each
 * (gsm-l1-rf.md fact 8); after the first init window since the start, each telegram's .again
 * (the Bright's R4 and R7 become R0 = 0, gsm-l1-rf-bright6pla.md fact 8). The end slot only
 * where the init telegrams leave it free. */
void l1_slots_rf_init(unsigned int bank) {
	struct l1hw_rf_init_telegram init[L1HW_RF_INIT_TELEGRAMS];
	unsigned int n = l1hw_rf_init_telegrams(init);

	for (unsigned int i = 0; i < n; i++)
		l1hw_tpu_slot(bank, L1_SLOT_RF_INIT + i, l1.rf_init_sent ? init[i].again : init[i].telegram,
		        init[i].bytes);
	if (L1_SLOT_RF_INIT + n <= L1_SLOT_RX_END)
		slot_end(bank);
}

/* The power scan's window: four monitors a frame (gsm-l1.md fact 13). */
void l1_publish_scan(unsigned int bank) {
	struct l1_win *w = l1_win_begin();

	l1_win_frame(w);
	for (unsigned int k = 0; k < L1_SCAN_PER_FRAME; k++)
		win_scan(w, L1_G_SCAN, k, (uint16_t)(0x0C2Au + 0x05F0u * k));
	l1_win_close(w);
	l1_publish(bank, w);
}
