/* SPDX-License-Identifier: MIT */
/*
 * The serving cell, its system information and the neighbour cells as the cell monitor shows
 * them (l23_cell.c): what layer23's cell selection (gsm322), radio resource (gsm48_rr) and the
 * L1CTL receive statistics hold, read with osmo_l23_cell(). Plain data, so that the caller needs
 * no Osmocom header. The layer 1's own values (AFC, the frequency error of the search, the
 * transmit power and timing advance as the DSP runs them) are platform/gsm_l1's, not here.
 */
#pragma once

#include <stdint.h>

#define L23_CELL_NEIGH_MAX 8u

/* Bands in the order of the RF scan table (l1hw_rf_channel(), enum gsm_l1_band). */
enum l23_band {
	L23_BAND_GSM900 = 0,
	L23_BAND_DCS1800 = 1,
	L23_BAND_PCS1900 = 2,
	L23_BAND_GSM850 = 3,
	L23_BAND_NONE = 0xFF,
};

#define L23_SI(si) (1u << (si)) /* bit si (1..6, 13) of l23_cell.si */

/* A neighbour cell. level_dbm and c1/c2 come from layer23's own averaging (RLA_C); the level
 * of a cell whose system information was not read is still a measurement. */
struct l23_neigh {
	uint16_t arfcn;    /* the channel's number, without the PCS bit */
	uint8_t band;      /* enum l23_band */
	uint8_t bsic;      /* 0xFF when the cell's SCH was not decoded */
	int8_t level_dbm;  /* RLA_C in dBm, -128 when there is no average yet */
	uint8_t c12_valid; /* c1 and c2 were calculated */
	int16_t c1, c2;
	uint8_t sync;      /* the neighbour's state: 1 its system information is known, else 0 */
};

struct l23_cell {
	/* The cell selection's state (cell selection, camped, connected). */
	uint8_t selected;  /* a serving cell is selected */
	uint8_t cs_state;  /* GSM322_Cx_* of the cell selection process */
	uint8_t mm_state;  /* GSM48_MM_SST_* of the mobility management */

	/* The serving cell. */
	uint16_t arfcn;    /* the channel's number, without the PCS bit */
	uint8_t band;      /* enum l23_band, L23_BAND_NONE when no cell is selected */
	uint8_t bsic;      /* 0xFF until the SCH was decoded */
	uint16_t mcc, mnc; /* the network */
	uint8_t mnc_3_digits;
	uint16_t lac, cell_id;
	uint16_t si;       /* L23_SI(n) for each system information type n received */
	int8_t level_dbm;  /* RLA_C in dBm, the averaged RXLEV, -128 when there is no average */
	uint8_t c12_valid;
	int16_t c1, c2;

	/* The cell selection parameters of the system information (SI3 and SI4). */
	int8_t ms_txpwr_max_cch; /* the coded MS-TXPWR-MAX-CCH of SI3: a GSM 05.05 power level;
	                          * -128 when not received */
	int8_t rxlev_acc_min_db; /* RXLEV-ACCESS-MIN in dB; -128 when not received */
	int8_t cell_resel_hyst_db;
	int32_t t3212;           /* the periodic update time in seconds; -1 when not received */
	uint8_t ccch_conf;       /* the control channel configuration (SI3), 0xFF when unknown */
	uint8_t ncc_permitted;   /* NCC-PERMITTED-PLMN (SI2 and SI6), 0xFF when unknown */
	uint8_t neci;            /* new establishment causes are allowed */
	uint8_t acs;             /* the cell reselection is up to the MS (SI3) */
	uint8_t gprs;            /* SI13 was received: the cell offers GPRS */
	uint8_t cell_barred;
	uint8_t attach_allowed;

	/* The dedicated channel (radio resource), when one is established. */
	uint8_t dm;        /* a dedicated channel is established */
	uint8_t chan_nr;   /* L1CTL's channel number */
	uint8_t tsc;
	uint8_t hopping;  /* frequency hopping */
	uint8_t maio, hsn;
	uint8_t cipher;    /* ciphering on */
	uint8_t cipher_alg; /* the A5 algorithm number (1, 3), 0 when not ciphered */
	uint8_t ta;        /* the timing advance the network ordered (0..63) */
	int8_t tx_power;   /* the uplink power control level the network ordered (MS-TXPWR-MAX-CCH,
	                    * then the SACCH's power control: -128 when none */

	/* The receive statistics of the L1CTL data indications since the last SACCH period: layer23
	 * resets them with every SACCH multiframe on a dedicated channel. */
	uint32_t meas_frames, meas_snr, meas_berr, meas_rxlev; /* sums over meas_frames blocks */

	/* The neighbour cells, strongest first, as layer23 knows them: in connected mode from the
	 * measurement results of the dedicated channel, else from the cell selection's list. */
	uint8_t neigh_n;
	struct l23_neigh neigh[L23_CELL_NEIGH_MAX];
};

/* The cell as the app's thread copied it after its last turn. Any thread. Returns 0, or -ENOTCONN
 * when no app runs. */
int osmo_l23_cell(struct l23_cell *out);
/* The copy, in the app's thread (l23_status.c calls it after each turn of the app's loop). */
void osmo_l23_cell_update(void);
