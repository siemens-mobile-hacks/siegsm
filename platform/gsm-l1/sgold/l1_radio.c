/* SPDX-License-Identifier: MIT */
/* The SGOLD's transceivers in the TPU windows (l1_radio.h; doc/hw/gsm-l1-sgold.md, "The windows"). */
#include <siegsm/port/l1hw.h>

#include "l1_radio.h"
#include "l1_txpwr.h"

#define DEC(d)  L1HW_TPU_DEC(d)
#define RF(s)   L1HW_TPU_RF(s)
#define TOUT(n) L1HW_TPU_TOUT(n)
#define ADC     L1HW_TPU_ADC

const struct l1_radio_lead *l1_radio_lead(enum l1_radio_use use) {
	static const struct l1_radio_lead hd155155 = {0x1B4, 0x166, 0x130, 0x11C};
	static const struct l1_radio_lead hd155155_serving = {0x262, 0x166, 0x130, 0x11C};
	static const struct l1_radio_lead hd155165 = {0x1D2, 0, 0x0EC, 0x11A};
	static const struct l1_radio_lead hd155165_monitor = {0x19E, 0, 0x0B8, 0x11A};
	static const struct l1_radio_lead pmb6270 = {0x1F0, 0x1DA, 0x0CE, 0x11C};

	switch (l1hw_rf_chip()) {
		case L1HW_RF_HD155155:
			return use == L1_USE_SERVING ? &hd155155_serving : &hd155155;
		case L1HW_RF_HD155165:
			return use == L1_USE_SERVING || use == L1_USE_MONITOR ? &hd155165_monitor : &hd155165;
		default:
			return &pmb6270;
	}
}

void l1_radio_tune(unsigned int bank, struct l1_radio_slots s, struct gsm_l1_channel c, unsigned int mode) {
	l1hw_tpu_slot(bank, s.channel, l1hw_rf_receive(c.band, c.arfcn, mode), 3);
	if (l1_radio_lead(L1_USE_RX)->second)
		l1hw_tpu_slot(bank, s.second, l1hw_rf_second(c.band, c.arfcn, false), 3);
}

void l1_radio_gain(unsigned int bank, unsigned int slot, enum l1_radio_use use, uint8_t band,
        uint16_t state) {
	(void)use;
	l1hw_tpu_slot(bank, slot, l1hw_rf_gain(band, state), l1hw_rf_gain_bytes());
}

uint16_t l1_radio_init_op(void) {
	return l1hw_rf_chip() == L1HW_RF_PMB6270 ? L1HW_TPU_CLEAR : L1HW_TPU_SET;
}

void l1_radio_calibrated(const struct l1_txpwr_cal *cal) {
	(void)cal; /* none of its telegrams depends on it */
}

/* An uplink burst's ticks ("An uplink burst"); 0: the chip has no such event. */
struct tx_ticks {
	uint16_t channel, second, band, txon, aux, adc, codon, tout0, ramp_on, antenna_gsm, antenna_dcs;
	uint16_t ramp_off_op;            /* the PMB6270's stock sets this event, the others' clear it */
	uint16_t ramp_off;               /* an access burst's; a normal one's is LONGER later, as all below */
	uint16_t off, band_off, end, txoff, codon_off;
};
#define LONGER 0x1E0u

static const struct tx_ticks TX_HD155155 = {
        .channel = 0xECE, .band = 0xEE0, .txon = 0xF38, .aux = 0xF4E, .adc = 0xFEC, .codon = 0x1002,
        .tout0 = 0x1036, .ramp_on = 0x107A, .antenna_gsm = 0x10B4, .antenna_dcs = 0x10B4,
        .ramp_off_op = L1HW_TPU_CLEAR, .ramp_off = 0x1372, .off = 0x13BC, .band_off = 0x13BE, .end = 0x13CA, .txoff = 0x13CA,
        .codon_off = 0x13CC,
};
/* With more dummy bits: the modulator runs before the transmitter is on. */
static const struct tx_ticks TX_HD155155_DUMMY = {
        .channel = 0xECE, .band = 0xEE0, .txon = 0xF50, .aux = 0xF4E, .adc = 0xFEC, .codon = 0xF4A,
        .tout0 = 0x1036, .ramp_on = 0x107A, .antenna_gsm = 0x10B4, .antenna_dcs = 0x10B4,
        .ramp_off_op = L1HW_TPU_CLEAR, .ramp_off = 0x1372, .off = 0x13BC, .band_off = 0x13BE, .end = 0x13CA, .txoff = 0x13CA,
        .codon_off = 0x13CC,
};
static const struct tx_ticks TX_HD155165 = {
        .channel = 0xF02, .band = 0x104A, .txon = 0x1006, .aux = 0x1008, .adc = 0xFEC, .codon = 0x1002,
        .tout0 = 0x105E, .ramp_on = 0x107A, .antenna_gsm = 0x109E, .antenna_dcs = 0x10A0,
        .ramp_off_op = L1HW_TPU_CLEAR, .ramp_off = 0x1372, .off = 0x13BC, .band_off = 0x13BE, .end = 0x13CA, .txoff = 0x13CA,
        .codon_off = 0x13CC,
};
static const struct tx_ticks TX_PMB6270 = {
        .channel = 0xE5A, .second = 0xE70, .band = 0xEE0, .txon = 0xFE6, .aux = 0x107C, .adc = 0xFEE,
        .codon = 0xFE0, .tout0 = 0x1036, .ramp_on = 0x107E, .antenna_gsm = 0x10B4, .antenna_dcs = 0x10B4,
        .ramp_off_op = L1HW_TPU_SET, .ramp_off = 0x1376, .off = 0x13B4, .band_off = 0x13CA, .end = 0x13B8, .txoff = 0x13C0,
        .codon_off = 0x13C2,
};

static const struct tx_ticks *ticks(void) {
	switch (l1hw_rf_chip()) {
		case L1HW_RF_HD155155:
			return l1hw_rf_dummy_by_driver() ? &TX_HD155155_DUMMY : &TX_HD155155;
		case L1HW_RF_HD155165:
			return &TX_HD155165;
		default:
			return &TX_PMB6270;
	}
}

void l1_radio_tx_slots(unsigned int bank, struct gsm_l1_channel c) {
	l1hw_tpu_slot(bank, L1_SLOT_TX_CHANNEL, l1hw_rf_transmit(c.band, c.arfcn), 3);
	if (ticks()->second)
		l1hw_tpu_slot(bank, L1_SLOT_TX_SECOND, l1hw_rf_second(c.band, c.arfcn, true), 3);
	l1hw_tpu_slot(bank, L1_SLOT_TX_AUX, l1hw_rf_transmit_aux(), l1hw_rf_transmit_aux_bytes());
	l1hw_tpu_slot_disable(bank, L1_SLOT_RX_END);
}

void l1_radio_tx_events(struct l1_win *w, bool high_band, bool normal) {
	const struct tx_ticks *t = ticks();
	unsigned int from = w->n, later = normal ? LONGER : 0u;

#define tx(op, g, at, tr) l1_win_sorted(w, from, (op), (g), (uint16_t)(at), (tr))
	tx(L1HW_TPU_SET, L1_G_TX, t->channel, RF(L1_SLOT_TX_CHANNEL));
	if (t->second)
		tx(L1HW_TPU_SET, L1_G_TX, t->second, RF(L1_SLOT_TX_SECOND));
	if (high_band)
		tx(L1HW_TPU_SET, L1_G_DCS, t->band + 2u, TOUT(8));
	else
		tx(L1HW_TPU_CLEAR, L1_G_GSM, t->band, TOUT(8));
	tx(L1HW_TPU_SET, L1_G_TX, t->txon, DEC(L1HW_TPU_TXON));
	tx(L1HW_TPU_SET, L1_G_TX, t->aux, RF(L1_SLOT_TX_AUX));
	tx(L1HW_TPU_SET, L1_G_TX, t->codon, DEC(L1HW_TPU_CODON));
	tx(L1HW_TPU_SET, L1_G_TX, t->tout0, TOUT(0));
	tx(L1HW_TPU_SET, L1_G_TX, t->ramp_on, 0x30);
	if (high_band)
		tx(L1HW_TPU_SET, L1_G_DCS, t->antenna_dcs, TOUT(3));
	else
		tx(L1HW_TPU_SET, L1_G_GSM, t->antenna_gsm, TOUT(2));
	if (normal) {
		tx(L1HW_TPU_SET, L1_G_ADC, 0x0F2E, TOUT(12));
		tx(L1HW_TPU_SET, L1_G_ADC, t->adc, ADC);
		tx(L1HW_TPU_SET, L1_G_TX, 0x132A, ADC);
		tx(L1HW_TPU_CLEAR, L1_G_ADC, 0x1334, TOUT(12));
		tx(L1HW_TPU_SET, L1_G_ADC, 0x13F2, DEC(L1HW_TPU_GP0));
	}
	tx(t->ramp_off_op, L1_G_TX, t->ramp_off + later, 0x31);
	tx(L1HW_TPU_CLEAR, L1_G_TX, t->off + later, TOUT(0) | TOUT(2) | TOUT(3));
	tx(L1HW_TPU_CLEAR, L1_G_TX, t->band_off + later, TOUT(8));
	if (t->end == t->txoff) {
		tx(L1HW_TPU_CLEAR, L1_G_TX, t->end + later, DEC(L1HW_TPU_TXOFF) | RF(L1_SLOT_RX_END));
	} else {
		tx(L1HW_TPU_CLEAR, L1_G_TX, t->end + later, RF(L1_SLOT_RX_END));
		tx(L1HW_TPU_CLEAR, L1_G_TX, t->txoff + later, DEC(L1HW_TPU_TXOFF));
	}
	tx(L1HW_TPU_CLEAR, L1_G_TX, t->codon_off + later, DEC(L1HW_TPU_CODON_OFF));
#undef tx
}
