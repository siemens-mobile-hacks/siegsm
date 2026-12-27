/* SPDX-License-Identifier: MIT */
/* The SGOLD2's transceivers in the TPU windows (l1_radio.h; doc/hw/gsm-l1.md, gsm-l1-rf.md). */
#include <siegsm/port/l1hw.h>

#include "l1_radio.h"
#include "l1_txpwr.h"

#define DEC(d) L1HW_TPU_DEC(d)
#define RF(s)  L1HW_TPU_RF(s)
#define TOUT(n) L1HW_TPU_TOUT(n)
#define ADC    L1HW_TPU_ADC
#define TRIG25 (1u << 25) /* the stock's trigger bit 25 (event word 1 bit 15), meaning unknown */

/* The receiver on 0x0190 ticks (25 bits) before a burst, the strobe 0x100 ticks into it. */
const struct l1_radio_lead *l1_radio_lead(enum l1_radio_use use) {
	static const struct l1_radio_lead lead = {.channel = 0x21A, .gain = 0x16C, .rxon = 0x98};
	static const struct l1_radio_lead serving = {.channel = 0x26C, .gain = 0x11C, .rxon = 0x98};

	return use == L1_USE_SERVING ? &serving : &lead;
}

void l1_radio_tune(unsigned int bank, struct l1_radio_slots s, struct gsm_l1_channel c, unsigned int mode) {
	l1hw_tpu_slot(bank, s.channel, l1hw_rf_receive(c.band, c.arfcn, mode), 3);
}

/*
 * The S68 keeps its stock trace's fixed gains: R2 0x12 in the receive window, 0x2D in the camp's
 * monitors, the start-up gain in the search and the scan (board-s68.md fact 76).
 */
#define S68_RX_R2  0x12u
#define S68_MON_R2 0x2Du

void l1_radio_gain(unsigned int bank, unsigned int slot, enum l1_radio_use use, uint8_t band,
        uint16_t state) {
	uint32_t r2;

	if (l1_agc_on() || use == L1_USE_SYNC || (use == L1_USE_MONITOR && l1.mode != L1_MODE_CAMP))
		r2 = l1hw_rf_gain(band, state);
	else
		r2 = l1hw_rf_gain_r2(use == L1_USE_RX ? S68_RX_R2 : S68_MON_R2);
	l1hw_tpu_slot(bank, slot, r2, 2);
}

uint16_t l1_radio_init_op(void) {
	return L1HW_TPU_SET;
}

void l1_radio_calibrated(const struct l1_txpwr_cal *cal) {
	l1hw_rf_am_loop(cal ? (const uint16_t(*)[2])cal->am_loop : NULL);
}

void l1_radio_tx_slots(unsigned int bank, struct gsm_l1_channel c) {
	l1hw_tpu_slot(bank, L1_SLOT_TX_CHANNEL, l1hw_rf_transmit(c.band, c.arfcn), 3);
	l1hw_tpu_slot(bank, L1_SLOT_TX_POWER, l1hw_rf_transmit_aux(), l1hw_rf_transmit_aux_bytes());
	l1hw_tpu_slot(bank, L1_SLOT_TX_R6, l1hw_rf_transmit_end(), 1);
	l1hw_tpu_slot_disable(bank, L1_SLOT_TX_R4);
}

#define tx(op, g, t, tr) l1_win_sorted(w, from, (op), (g), (uint16_t)(t), (tr))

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

static const struct tx_ticks TX_E71 = {
        .r1 = 0x0EF8, .txon = 0x0F38, .adc = 0x0FD4, .codon = 0x0FE4, .ramp_on = 0x1072,
        .tout8_gsm = 0x102C, .tout8_dcs = 0x102E, .pa = 0x1030, .r3 = 0x0FEE,
        .band_gsm = 0x10C4, .band_dcs = 0x10C6,
        .ramp_off_access = 0x1370, .ramp_off_normal = 0x1550, .txoff_access = 0x13CA,
        .txoff_normal = 0x15AA, .r6_before = 0x22, .r4_before = 0x0A,
};

/* The end of a transmit: R4 (the Bright's R6, then R4), the band pins, TXON, CODON, then decoder
 * 22, T_OUT0, T_OUT8 and trigger 25 cleared. TXON's clear is the anchor. */
static void tx_end(struct l1_win *w, unsigned int from, const struct tx_ticks *t, uint16_t txoff) {
	if (t->r6_before)
		tx(L1HW_TPU_CLEAR, L1_G_TX, txoff - t->r6_before, RF(L1_SLOT_TX_R6));
	tx(L1HW_TPU_CLEAR, L1_G_TX, txoff - 0x1Au, TOUT(2) | TOUT(3));
	tx(L1HW_TPU_CLEAR, L1_G_TX, txoff - t->r4_before, RF(L1_SLOT_TX_R4));
	tx(L1HW_TPU_CLEAR, L1_G_TX, txoff, DEC(L1HW_TPU_TXOFF));
	tx(L1HW_TPU_CLEAR, L1_G_TX, txoff + 2u, DEC(L1HW_TPU_CODON_OFF));
	tx(L1HW_TPU_CLEAR, L1_G_TX, txoff + 4u, DEC(22) | TOUT(0) | TOUT(8) | TRIG25);
}

/*
 * An uplink burst, access or normal: the DSP's words carry the content. TXON, then CODON (the
 * burst start). The band's events are in group 2 on GSM900 and 3 on DCS1800: T_OUT8 (the RF
 * chip's band bit) set or cleared, the band pin T_OUT2 or T_OUT3. The power telegram R3 and the
 * PA strobe (decoder 22 cleared) are in group 20 on both. RF triggers 48 and 49 are the
 * transmitter's ramp. A normal burst adds T_OUT12 and the ADC readings
 * in group 15 and runs 0x1E0 ticks longer.
 */
void l1_radio_tx_events(struct l1_win *w, bool high_band, bool normal) {
	enum l1hw_rf_tx_layout layout = l1hw_rf_tx_layout();
	const struct tx_ticks *t = layout == L1HW_RF_TX_E71 ? &TX_E71
	                         : layout == L1HW_RF_TX_S75 ? &TX_S75 : &TX_EL71;
	unsigned int from = w->n;

	tx(L1HW_TPU_SET, L1_G_TX, t->r1, RF(L1_SLOT_TX_CHANNEL));
	if (normal)
		tx(L1HW_TPU_SET, L1_G_ADC, 0x0F2E, TOUT(12));
	tx(L1HW_TPU_SET, L1_G_TX, t->txon, DEC(L1HW_TPU_TXON));
	tx(L1HW_TPU_SET, L1_G_TX, 0x0F8C, TOUT(0));
	if (normal)
		tx(L1HW_TPU_SET, L1_G_ADC, t->adc, ADC);
	tx(L1HW_TPU_SET, L1_G_TX, t->codon, DEC(L1HW_TPU_CODON));
	tx(L1HW_TPU_SET, L1_G_TX, t->tout8_gsm - 0x14u, TRIG25);
	if (high_band) {
		tx(L1HW_TPU_CLEAR, L1_G_DCS, t->tout8_dcs, TOUT(8));
		tx(L1HW_TPU_SET, L1_G_DCS, t->band_dcs, TOUT(3));
	} else {
		tx(L1HW_TPU_SET, L1_G_GSM, t->tout8_gsm, TOUT(8));
		tx(L1HW_TPU_SET, L1_G_GSM, t->band_gsm, TOUT(2));
	}
	tx(L1HW_TPU_CLEAR, L1_G_PA, t->pa, DEC(22));
	tx(L1HW_TPU_SET, L1_G_PA, t->r3, RF(L1_SLOT_TX_POWER));
	tx(L1HW_TPU_SET, L1_G_TX, t->ramp_on, 0x30);
	if (normal) {
		tx(L1HW_TPU_SET, L1_G_TX, 0x132A, ADC);
		tx(L1HW_TPU_CLEAR, L1_G_ADC, 0x1334, TOUT(12));
		tx(L1HW_TPU_SET, L1_G_ADC, 0x13F2, DEC(10)); /* the ramp strobe, decoder 10 */
		tx(L1HW_TPU_SET, L1_G_TX, t->ramp_off_normal, 0x31);
		tx_end(w, from, t, t->txoff_normal);
	} else {
		tx(L1HW_TPU_SET, L1_G_TX, t->ramp_off_access, 0x31);
		tx_end(w, from, t, t->txoff_access);
	}
}
