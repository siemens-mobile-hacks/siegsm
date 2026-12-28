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
#define TRIG25 (1u << 25) /* the stock's trigger bit 25 (event word 1 bit 15), meaning unknown */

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
	bool s68 = l1hw_rf_tx_layout() == L1HW_RF_TX_S68;

	L1_WIN_SET(w, L1_G_RX, s68 ? 0x0084 : 0x003C, RF(L1_SLOT_RX_CHANNEL));
	L1_WIN_SET(w, L1_G_RX, s68 ? 0x016A : 0x00EA, RF(L1_SLOT_RX_GAIN));
	L1_WIN_SET(w, L1_G_RX, 0x01BE, DEC(L1HW_TPU_RXON));
	L1_WIN_SET(w, L1_G_RX, 0x0256, DEC(L1HW_TPU_EQON));
	L1_WIN_CLR(w, L1_G_RX, 0x075A, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, L1_G_RX, 0x075C, DEC(L1HW_TPU_RXOFF));
}

/* The serving cell's level, measured on its own in monitor mode. */
void l1_win_monitor(struct l1_win *w) {
	bool s68 = l1hw_rf_tx_layout() == L1HW_RF_TX_S68;

	L1_WIN_SET(w, L1_G_MON, s68 ? 0x1D20 : 0x1C52, RF(L1_SLOT_MON_CHANNEL));
	L1_WIN_SET(w, L1_G_MON, s68 ? 0x1E06 : 0x1DA2, RF(L1_SLOT_MON_GAIN));
	L1_WIN_SET(w, L1_G_MON, 0x1E26, DEC(L1HW_TPU_RXON));
	L1_WIN_SET(w, L1_G_MON, 0x1EBE, DEC(L1HW_TPU_MONON));
	L1_WIN_CLR(w, L1_G_MON, 0x20CE, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, L1_G_MON, 0x20D0, DEC(L1HW_TPU_RXOFF));
}

/* EL71 A0CBA324, A0CB9F28: no gap between the timeslots, so the synthesiser keeps its telegrams' slots. */
void l1_win_interference(struct l1_win *w) {
	for (uint16_t base = 0x003C; base < 4u * 1250u; base += 1250u) {
		L1_WIN_SET(w, L1_G_MON, base, RF(L1_SLOT_MON_CHANNEL));
		L1_WIN_SET(w, L1_G_MON, base + 0xAE, RF(L1_SLOT_MON_GAIN));
		L1_WIN_SET(w, L1_G_MON, base + 0x182, DEC(L1HW_TPU_RXON));
		L1_WIN_SET(w, L1_G_MON, base + 0x21A, DEC(L1HW_TPU_MONON));
		L1_WIN_CLR(w, L1_G_MON, base + 0x42C, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
		L1_WIN_CLR(w, L1_G_MON, base + 0x42E, DEC(L1HW_TPU_RXOFF));
	}
}

/* Monitor k at one of the stock's bases: three in the camp, four in the scan. */
static const uint16_t NB_BASE[L1_SCAN_PER_FRAME] = {0x0A10, 0x1000, 0x15F0, 0x1BE0};

void l1_win_neighbour(struct l1_win *w, unsigned int k) {
	uint16_t base = NB_BASE[k];

	L1_WIN_SET(w, L1_G_NB, base, RF(L1_SLOT_SCAN_CHANNEL(k)));
	L1_WIN_SET(w, L1_G_NB, base + 0xAE, RF(L1_SLOT_SCAN_GAIN(k)));
	L1_WIN_SET(w, L1_G_NB, base + 0x182, DEC(L1HW_TPU_RXON));
	L1_WIN_SET(w, L1_G_NB, base + 0x21A, DEC(L1HW_TPU_MONON));
	L1_WIN_CLR(w, L1_G_NB, base + 0x42A, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, L1_G_NB, base + 0x42C, DEC(L1HW_TPU_RXOFF));
}

/* The transmit events go through a buffer and into the window in tick order: the TPU runs a
 * window's events in list order, and the transceivers' times interleave differently. */
#define TX_EVENTS 24u
struct tx_buf {
	unsigned int n;
	struct l1hw_tpu_event ev[TX_EVENTS];
};

static void tx_add(struct tx_buf *b, uint16_t op, unsigned int group, uint16_t tick, uint32_t tr) {
	unsigned int i = b->n;

	if (b->n >= TX_EVENTS)
		return;
	for (; i > 0 && b->ev[i - 1].tick > tick; i--)
		b->ev[i] = b->ev[i - 1];
	b->ev[i] = (struct l1hw_tpu_event){.op = op, .group = (uint8_t)group, .tick = tick, .triggers = tr};
	b->n++;
}

#define TX(op, g, t, tr) tx_add(b, (op), (g), (uint16_t)(t), (tr))

/*
 * An uplink burst's ticks, from the stock's window templates (gsm-l1.md fact 28: the EL71's at
 * A0CB9C16, the S75's at A0CF11A2, the E71's at A0CAD1EA).
 */
struct tx_ticks {
	uint16_t r1, txon, adc, codon, ramp_on, pa, r3;
	uint16_t tout8_gsm, tout8_dcs, band_gsm, band_dcs;
	uint16_t ramp_off_access, ramp_off_normal, txoff_access, txoff_normal;
	uint16_t r6_before; /* R6 = 0 this long before TXON's clear, or 0: none */
	uint16_t r4_before; /* R4 = 0 this long before it */
};

static const struct tx_ticks TX_EL71 = {
        .r1 = 0x0EF4, .txon = 0x0F34, .adc = 0x0FEC, .codon = 0x0FFE, .ramp_on = 0x1076,
        .tout8_gsm = 0x1028, .tout8_dcs = 0x102A, .pa = 0x102C, .r3 = 0x1066,
        .band_gsm = 0x10C0, .band_dcs = 0x10C0,
        .ramp_off_access = 0x1372, .ramp_off_normal = 0x1552, .txoff_access = 0x13C6,
        .txoff_normal = 0x15A6, .r4_before = 0x1C,
};

static const struct tx_ticks TX_S75 = {
        .r1 = 0x0EF8, .txon = 0x0F38, .adc = 0x0FEC, .codon = 0x1002, .ramp_on = 0x107A,
        .tout8_gsm = 0x102C, .tout8_dcs = 0x102E, .pa = 0x1030, .r3 = 0x106A,
        .band_gsm = 0x10C4, .band_dcs = 0x10C6,
        .ramp_off_access = 0x1376, .ramp_off_normal = 0x1556, .txoff_access = 0x13CA,
        .txoff_normal = 0x15AA, .r4_before = 0x1C,
};

/* S68v52, board-s68.md. TXONPA is a separate output, with its own off edge.
 * The opposite polarity of T_OUT8 and CODON before TXON are intentional. */
static void tx_s68(struct l1_win *w, bool high, bool normal) {
	uint16_t end = normal ? 0x15A4 : 0x13C4;

	L1_WIN_SET(w, L1_G_TX, 0x0F02, RF(L1_SLOT_TX_CHANNEL));
	if (normal)
		L1_WIN_SET(w, L1_G_ADC, 0x0F2E, TOUT(12));
	L1_WIN_SET(w, L1_G_TX, 0x0F8C, TOUT(0));
	if (normal)
		L1_WIN_SET(w, L1_G_ADC, 0x0FEC, ADC);
	L1_WIN_SET(w, L1_G_TX, 0x0FFC, DEC(L1HW_TPU_CODON));
	L1_WIN_SET(w, L1_G_TX, 0x1000, DEC(L1HW_TPU_TXON));
	L1_WIN_SET(w, L1_G_PA, 0x1008, RF(L1_SLOT_TX_POWER));
	L1_WIN_SET(w, L1_G_TX, 0x1012, TRIG25);
	L1_WIN_CLR(w, L1_G_PA, 0x1030, DEC(22));
	if (high)
		L1_WIN_SET(w, L1_G_DCS, 0x1048, TOUT(8));
	else
		L1_WIN_CLR(w, L1_G_GSM, 0x1046, TOUT(8));
	L1_WIN_SET(w, L1_G_TX, 0x105A, TOUT(4));
	L1_WIN_SET(w, L1_G_TX, 0x107A, 0x30);
	if (high)
		L1_WIN_SET(w, L1_G_DCS, 0x10A2, TOUT(3));
	else
		L1_WIN_SET(w, L1_G_GSM, 0x10A0, TOUT(2));
	if (normal) {
		L1_WIN_SET(w, L1_G_TX, 0x132A, ADC);
		L1_WIN_CLR(w, L1_G_ADC, 0x1334, TOUT(12));
		L1_WIN_SET(w, L1_G_ADC, 0x13F2, DEC(10));
	}
	L1_WIN_SET(w, L1_G_TX, end - 0x54, 0x31);
	L1_WIN_CLR(w, L1_G_TX, end - 12, TOUT(4));
	L1_WIN_CLR(w, L1_G_TX, end - 10, RF(L1_SLOT_TX_R4));
	L1_WIN_CLR(w, L1_G_TX, end - 8, TOUT(2) | TOUT(3));
	L1_WIN_CLR(w, L1_G_TX, end, DEC(L1HW_TPU_TXOFF));
	L1_WIN_CLR(w, L1_G_TX, end + 2, DEC(L1HW_TPU_CODON_OFF));
	L1_WIN_CLR(w, L1_G_TX, end + 4, DEC(22) | TRIG25);
	L1_WIN_CLR(w, L1_G_TX, end + 6, TOUT(8));
	L1_WIN_CLR(w, L1_G_TX, end + 10, TOUT(0));
}

static const struct tx_ticks TX_E71 = {
        .r1 = 0x0EF8, .txon = 0x0F38, .adc = 0x0FD4, .codon = 0x0FE4, .ramp_on = 0x1072,
        .tout8_gsm = 0x102C, .tout8_dcs = 0x102E, .pa = 0x1030, .r3 = 0x0FEE,
        .band_gsm = 0x10C4, .band_dcs = 0x10C6,
        .ramp_off_access = 0x1370, .ramp_off_normal = 0x1550, .txoff_access = 0x13CA,
        .txoff_normal = 0x15AA, .r6_before = 0x22, .r4_before = 0x0A,
};

/* The end of a transmit: R4 (the Bright's R6, then R4), the band pins, TXON, CODON, then decoder
 * 22, T_OUT0, T_OUT8 and trigger 25 cleared. TXON's clear is the anchor. */
static void tx_end(struct tx_buf *b, const struct tx_ticks *t, uint16_t txoff) {
	if (t->r6_before)
		TX(L1HW_TPU_CLEAR, L1_G_TX, txoff - t->r6_before, RF(L1_SLOT_TX_R6));
	TX(L1HW_TPU_CLEAR, L1_G_TX, txoff - 0x1Au, TOUT(2) | TOUT(3));
	TX(L1HW_TPU_CLEAR, L1_G_TX, txoff - t->r4_before, RF(L1_SLOT_TX_R4));
	TX(L1HW_TPU_CLEAR, L1_G_TX, txoff, DEC(L1HW_TPU_TXOFF));
	TX(L1HW_TPU_CLEAR, L1_G_TX, txoff + 2u, DEC(L1HW_TPU_CODON_OFF));
	TX(L1HW_TPU_CLEAR, L1_G_TX, txoff + 4u, DEC(22) | TOUT(0) | TOUT(8) | TRIG25);
}

/*
 * An uplink burst, access or normal: the DSP's words carry the content. TXON, then CODON (the
 * burst start). The band's events are in group 2 on GSM900 and 3 on DCS1800: T_OUT8 (the RF
 * chip's band bit) set or cleared, the band pin T_OUT2 or T_OUT3. The power telegram R3 and the
 * PA strobe (decoder 22 cleared) are in group 20 on both. RF triggers 48 and 49 are the
 * transmitter's ramp. A normal burst adds T_OUT12 and the ADC readings
 * in group 15 and runs 0x1E0 ticks longer.
 */
static void tx_events(struct l1_win *w, bool high_band, bool normal) {
	enum l1hw_rf_tx_layout layout = l1hw_rf_tx_layout();
	if (layout == L1HW_RF_TX_S68) {
		tx_s68(w, high_band, normal);
		return;
	}
	const struct tx_ticks *t = layout == L1HW_RF_TX_E71 ? &TX_E71
	                         : layout == L1HW_RF_TX_S75 ? &TX_S75 : &TX_EL71;
	struct tx_buf buf = {0}, *b = &buf;

	TX(L1HW_TPU_SET, L1_G_TX, t->r1, RF(L1_SLOT_TX_CHANNEL));
	if (normal)
		TX(L1HW_TPU_SET, L1_G_ADC, 0x0F2E, TOUT(12));
	TX(L1HW_TPU_SET, L1_G_TX, t->txon, DEC(L1HW_TPU_TXON));
	TX(L1HW_TPU_SET, L1_G_TX, 0x0F8C, TOUT(0));
	if (normal)
		TX(L1HW_TPU_SET, L1_G_ADC, t->adc, ADC);
	TX(L1HW_TPU_SET, L1_G_TX, t->codon, DEC(L1HW_TPU_CODON));
	TX(L1HW_TPU_SET, L1_G_TX, t->tout8_gsm - 0x14u, TRIG25);
	if (high_band) {
		TX(L1HW_TPU_CLEAR, L1_G_DCS, t->tout8_dcs, TOUT(8));
		TX(L1HW_TPU_SET, L1_G_DCS, t->band_dcs, TOUT(3));
	} else {
		TX(L1HW_TPU_SET, L1_G_GSM, t->tout8_gsm, TOUT(8));
		TX(L1HW_TPU_SET, L1_G_GSM, t->band_gsm, TOUT(2));
	}
	TX(L1HW_TPU_CLEAR, L1_G_PA, t->pa, DEC(22));
	TX(L1HW_TPU_SET, L1_G_PA, t->r3, RF(L1_SLOT_TX_POWER));
	TX(L1HW_TPU_SET, L1_G_TX, t->ramp_on, 0x30);
	if (normal) {
		TX(L1HW_TPU_SET, L1_G_TX, 0x132A, ADC);
		TX(L1HW_TPU_CLEAR, L1_G_ADC, 0x1334, TOUT(12));
		TX(L1HW_TPU_SET, L1_G_ADC, 0x13F2, DEC(10)); /* the ramp strobe, decoder 10 */
		TX(L1HW_TPU_SET, L1_G_TX, t->ramp_off_normal, 0x31);
		tx_end(b, t, t->txoff_normal);
	} else {
		TX(L1HW_TPU_SET, L1_G_TX, t->ramp_off_access, 0x31);
		tx_end(b, t, t->txoff_access);
	}
	for (unsigned int i = 0; i < b->n; i++)
		l1_win_add(w, b->ev[i].op, b->ev[i].group, b->ev[i].tick, b->ev[i].triggers);
}

/* Transmitting not allowed (gsm_l1.h): the requests that transmit are refused already; no TXON
 * either way. The timing advance is an ADVANCE event of eight ticks a bit earlier ahead of the
 * burst and one of 0 after it (gsm-l1.md fact 29). */
void l1_win_tx(struct l1_win *w, bool high_band, unsigned int timing_advance, bool normal) {
	uint16_t earlier = (uint16_t)((0u - (timing_advance & 0x3Fu) * 8u) & 0x7FFFu);

	if (!l1_tx_allowed)
		return;
	/* Never truncate the S68's PA-off edge. Reserve both advances and the closing event. */
	if (l1hw_rf_tx_layout() == L1HW_RF_TX_S68 && w->n + (normal ? 25u : 20u) + 3u > L1HW_TPU_MAX_EVENTS)
		return;
	l1_win_add(w, L1HW_TPU_ADVANCE, L1_G_TX, earlier, 0);
	tx_events(w, high_band, normal);
	l1_win_add(w, L1HW_TPU_ADVANCE, L1_G_TX, 0, 0);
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
	for (unsigned int i = 0, at = 0; i < n; i++, at++) {
		at += init[i].gap;
		L1_WIN_SET(w, 3, 0x07D0 + 0x64 * at, RF(L1_SLOT_RF_INIT + i));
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
	L1_WIN_SET(w, 1, 0x003C, RF(L1_SLOT_RX_CHANNEL));
	L1_WIN_SET(w, 1, 0x00EA, RF(L1_SLOT_RX_GAIN));
	L1_WIN_SET(w, 1, 0x01BE, DEC(L1HW_TPU_RXON));
	L1_WIN_SET(w, 1, 0x0256, DEC(L1HW_TPU_FCON));
	L1_WIN_CLR(w, 8, 0x2E6C, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, 8, 0x2E6E, DEC(L1HW_TPU_RXOFF));
	l1_win_close(w);
	l1_publish(bank, w);
}

/* EL71 A0A73CFC: the SCH window's own events, moved to the burst by the first ADVANCE. */
void l1_publish_neighbour_sch(unsigned int bank, uint16_t at) {
	struct l1_win *w = l1_win_begin();

	l1_win_frame(w);
	l1_win_add(w, L1HW_TPU_ADVANCE, 10, at, 0);
	L1_WIN_CLR(w, 1, 0x000C, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, 1, 0x000E, DEC(L1HW_TPU_RXOFF));
	L1_WIN_SET(w, 1, 0x003C, RF(L1_SLOT_RX_CHANNEL));
	L1_WIN_SET(w, 1, 0x00EA, RF(L1_SLOT_RX_GAIN));
	L1_WIN_SET(w, 1, 0x01BE, DEC(L1HW_TPU_RXON));
	L1_WIN_SET(w, 1, 0x0256, DEC(L1HW_TPU_SCON));
	L1_WIN_CLR(w, 1, 0x075C, DEC(L1HW_TPU_RX_CLEAR) | RF(L1_SLOT_RX_END));
	L1_WIN_CLR(w, 1, 0x075E, DEC(L1HW_TPU_RXOFF));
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

static uint32_t gain_telegram(struct gsm_l1_channel c, uint16_t *state) {
	*state = l1_agc_gain(c);
	return l1hw_rf_gain(*state);
}

void l1_slots_receive(unsigned int bank, struct gsm_l1_channel c, uint16_t state) {
	uint32_t r2 = l1hw_rf_gain(state);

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

static void slots_monitor(unsigned int bank, struct gsm_l1_channel c, uint32_t r2) {
	l1hw_tpu_slot(bank, L1_SLOT_MON_CHANNEL, l1hw_rf_receive(c.band, c.arfcn, L1HW_RF_MODE_MONITOR), 3);
	l1hw_tpu_slot(bank, L1_SLOT_MON_GAIN, r2, 2);
	slot_end(bank);
}

uint16_t l1_slots_monitor(unsigned int bank, struct gsm_l1_channel c) {
	uint16_t state;
	uint32_t r2 = gain_telegram(c, &state);

	slots_monitor(bank, c, r2);
	return state;
}

void l1_slots_monitor_at(unsigned int bank, struct gsm_l1_channel c, uint16_t state) {
	slots_monitor(bank, c, l1hw_rf_gain(state));
}

uint16_t l1_slots_neighbour(unsigned int bank, unsigned int k, struct gsm_l1_channel c) {
	uint16_t state;
	uint32_t r2 = gain_telegram(c, &state);


	l1hw_tpu_slot(bank, L1_SLOT_SCAN_CHANNEL(k), l1hw_rf_receive(c.band, c.arfcn, L1HW_RF_MODE_MONITOR), 3);
	l1hw_tpu_slot(bank, L1_SLOT_SCAN_GAIN(k), r2, 2);
	slot_end(bank);
	return state;
}

void l1_slots_transmit(unsigned int bank, struct gsm_l1_channel c) {
	l1hw_tpu_slot(bank, L1_SLOT_TX_CHANNEL, l1hw_rf_transmit(c.band, c.arfcn), 3);
	l1hw_tpu_slot(bank, L1_SLOT_TX_POWER, l1hw_rf_transmit_aux(), l1hw_rf_transmit_aux_bytes());
	l1hw_tpu_slot(bank, L1_SLOT_TX_R6, l1hw_rf_transmit_end(), 1);
	l1hw_tpu_slot_disable(bank, L1_SLOT_TX_R4);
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
		l1_win_neighbour(w, k);
	l1_win_close(w);
	l1_publish(bank, w);
}
