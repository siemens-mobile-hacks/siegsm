/* SPDX-License-Identifier: MIT */
/*
 * HD155153NP telegrams (doc/hw/gsm-l1-rf.md): the receive channel telegram from the band and the
 * ARFCN (fact 6), the transmit one at the uplink frequency + 80 MHz, or + 82 MHz where the stock
 * sets TX_OFFSET (fact 7; the stock's DCS 512, DCS 700 and GSM900 30 telegrams), the gain
 * telegram from the gain state (fact 11). The pin and rail sequence is the stock's (facts 1-3).
 * The S68's HD155165BP takes the same telegrams with the stock S68's TX_OFFSET ranges, start-up
 * gain, init telegrams and transmit R3 (doc/hw/board-s68.md facts 73-77).
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <board.h>
#include <hal/gpio.h>
#include <hal/os.h>
#include <hal/pmic.h>
#include <hal/rf.h>

/* RF_STR0, ALT0 = TPU RFSTR0 (bsp lib/data/pmb8876.cfg; both phones). */
#define RF_STR0_PIN 56u

/* R1: bits 1:0 band (0 GSM850, 1 GSM900, 2 DCS1800, 3 PCS1900: fact 5), bits 15:2 divider, bit
 * 16 RECEIVE, bit 18 TX_OFFSET, bits 20:19 MODE. A telegram is the register's value in bits
 * 23:3 and its address in bits 2:0. */
#define R1 1u
#define R2 2u
#define R3 3u
#define R1_BAND(b)     ((uint32_t)(b) << 3)
#define R1_DIVIDER(d)  ((uint32_t)(d) << 5)
#define R1_RECEIVE     (1u << 19)
#define R1_TX_OFFSET   (1u << 21)
#define R1_MODE(m)     ((uint32_t)(m) << 22)
#define R2_FRONT_END(f) ((uint32_t)(f) << 9)
#define R2_PGA(p)      ((uint32_t)(p) << 3)

/* The chip's band code of each band. */
static const uint8_t BAND_CODE[HAL_RF_BANDS] = {1, 2, 3, 0};

struct band_desc {
	uint16_t first, last; /* ARFCNs: one range here, E-GSM is in divider() */
	uint32_t duplex_hz; /* downlink minus uplink */
};

static const struct band_desc BANDS[HAL_RF_BANDS] = {
        {0, 124, 45000000u},
        {512, 885, 95000000u},
        {512, 810, 80000000u},
        {128, 251, 45000000u},
};

/* The scan order of gsm-l1.md fact 13: E-GSM follows GSM900. */
static const struct {
	uint8_t band;
	uint16_t first, count;
} SCAN[] = {
        {HAL_RF_GSM900, 0, 125},
        {HAL_RF_GSM900, 975, 49},
        {HAL_RF_DCS1800, 512, 374},
        {HAL_RF_PCS1900, 512, 299},
        {HAL_RF_GSM850, 128, 124},
};

struct hal_rf_channel hal_rf_channel(unsigned int index) {
	for (size_t i = 0; i < sizeof(SCAN) / sizeof(SCAN[0]); i++) {
		if (index < SCAN[i].count)
			return (struct hal_rf_channel){SCAN[i].band, (uint16_t)(SCAN[i].first + index)};
		index -= SCAN[i].count;
	}
	return (struct hal_rf_channel){HAL_RF_BANDS, 0};
}

unsigned int hal_rf_index(uint8_t band, uint16_t arfcn) {
	unsigned int index = 0;

	if (band >= HAL_RF_BANDS)
		return HAL_RF_CHANNELS;
	for (size_t i = 0; i < sizeof(SCAN) / sizeof(SCAN[0]); i++) {
		if (SCAN[i].band == band && arfcn >= SCAN[i].first &&
		        arfcn < SCAN[i].first + SCAN[i].count)
			return index + (arfcn - SCAN[i].first);
		index += SCAN[i].count;
	}
	return HAL_RF_CHANNELS;
}

static bool low_band(uint8_t band) {
	return band == HAL_RF_GSM900 || band == HAL_RF_GSM850;
}

/*
 * The downlink in the divider's units: 200 kHz in the DCS 1800 and PCS 1900 bands and 100 kHz in
 * the low ones (fact 6). E-GSM 975-1023 lies below the GSM 900 range's end.
 */
static uint32_t divider(uint8_t band, uint16_t arfcn) {
	if (band >= HAL_RF_BANDS || hal_rf_index(band, arfcn) == HAL_RF_CHANNELS)
		return 0;
	switch (band) {
		case HAL_RF_GSM900:
			return arfcn >= 975 ? 9350u - 2u * (1024u - arfcn) : 9350u + 2u * arfcn;
		case HAL_RF_DCS1800:
			return 9026u + (arfcn - 512u);
		case HAL_RF_PCS1900:
			return 9651u + (arfcn - 512u);
		default:
			return 8692u + 2u * (arfcn - 128u);
	}
}

uint32_t hal_rf_downlink_hz(uint8_t band, uint16_t arfcn) {
	return divider(band, arfcn) * (low_band(band) ? 100000u : 200000u);
}

#define S68 fw89_board_is(FW89_PHONE_S68)

uint16_t hal_rf_gain_initial(void) {
	return S68 ? HAL_RF_GAIN(2, 22) : HAL_RF_GAIN(1, 15);
}

int16_t hal_rf_level_ref(void) {
	return S68 ? 207 : 48;
}

/* The stock sets TX_OFFSET for E-GSM 975-1023, DCS 662-885 and GSM850 205-213 (fact 6); the stock
 * S68 for GSM900 0-5 and 975-1023, all of DCS and PCS 552-570, 652-670 and 752-770 (board-s68.md
 * fact 75; it never tunes GSM850). */
static bool tx_offset(uint8_t band, uint16_t arfcn) {
	if (S68) {
		switch (band) {
			case HAL_RF_GSM900:
				return arfcn <= 5 || arfcn >= 975;
			case HAL_RF_DCS1800:
				return true;
			case HAL_RF_PCS1900:
				return (arfcn >= 552 && arfcn <= 570) || (arfcn >= 652 && arfcn <= 670) ||
				        (arfcn >= 752 && arfcn <= 770);
			default:
				return false;
		}
	}
	switch (band) {
		case HAL_RF_GSM900:
			return arfcn >= 975;
		case HAL_RF_DCS1800:
			return arfcn >= 662;
		case HAL_RF_GSM850:
			return arfcn >= 205 && arfcn <= 213;
		default:
			return false;
	}
}

uint32_t hal_rf_receive(uint8_t band, uint16_t arfcn, unsigned int mode) {
	if (divider(band, arfcn) == 0)
		return 0;
	return R1 | R1_DIVIDER(divider(band, arfcn)) | R1_BAND(BAND_CODE[band]) | R1_RECEIVE |
	        (tx_offset(band, arfcn) ? R1_TX_OFFSET : 0) | R1_MODE(mode & 3u);
}

uint32_t hal_rf_transmit(uint8_t band, uint16_t arfcn) {
	if (divider(band, arfcn) == 0)
		return 0;
	/* The synthesiser at the uplink frequency + 80 MHz, or + 82 MHz with TX_OFFSET: the offset
	 * in the divider's units (DCS 512: 9026 - 75 = 0x22F7; DCS 700: 9214 - 65 = 0x23BD; GSM900
	 * 30: 9410 + 350 = 0x2620). */
	uint32_t unit = low_band(band) ? 100000u : 200000u;
	uint32_t offset = (tx_offset(band, arfcn) ? 82000000u : 80000000u) / unit;
	uint32_t div = divider(band, arfcn) + offset - BANDS[band].duplex_hz / unit;

	return R1 | R1_DIVIDER(div) | R1_BAND(BAND_CODE[band]) |
	        (tx_offset(band, arfcn) ? R1_TX_OFFSET : 0);
}

uint32_t hal_rf_transmit_aux(void) {
	return S68 ? R3 : R3 | 0x3F81u << 3;
}

unsigned int hal_rf_transmit_aux_bytes(void) {
	return S68 ? 1 : 3;
}

uint32_t hal_rf_gain_r2(uint8_t r2) {
	return R2 | (uint32_t)r2 << 3;
}

uint32_t hal_rf_gain(uint16_t gain) {
	static const uint8_t FRONT_END[3] = {3, 2, 0};

	return R2 | R2_FRONT_END(FRONT_END[HAL_RF_GAIN_RANGE(gain) % 3u]) | R2_PGA(HAL_RF_GAIN_STEP(gain));
}

/* R4 = 0x01 (one byte), R5 = 0 and 0x000A01, R6 four values, R0 = 0x000021 (board-s68.md fact 74). */
static unsigned int init_telegrams_s68(struct hal_rf_init_telegram slots[HAL_RF_INIT_TELEGRAMS]) {
	static const struct {
		uint32_t reg, value;
		unsigned int bytes;
	} init[] = {
	        {4, 0x01, 1},     {5, 0x000000, 3}, {5, 0x000A01, 3}, {6, 0x000000, 3},
	        {6, 0x1F8989, 3}, {6, 0x00221A, 3}, {6, 0x000003, 3}, {0, 0x000021, 3},
	};

	for (unsigned int i = 0; i < sizeof(init) / sizeof(init[0]); i++)
		slots[i] = (struct hal_rf_init_telegram){init[i].value << 3 | init[i].reg, init[i].bytes};
	return sizeof(init) / sizeof(init[0]);
}

static uint16_t am_loop[HAL_RF_AM_LOOP_PAIRS][2];
static bool am_loop_set;

void hal_rf_am_loop(const uint16_t pairs[HAL_RF_AM_LOOP_PAIRS][2]) {
	if (S68)
		return;
	am_loop_set = pairs != NULL;
	for (unsigned int i = 0; pairs && i < HAL_RF_AM_LOOP_PAIRS; i++) {
		am_loop[i][0] = pairs[i][0];
		am_loop[i][1] = pairs[i][1];
	}
}

unsigned int hal_rf_init_telegrams(struct hal_rf_init_telegram slots[HAL_RF_INIT_TELEGRAMS]) {
	/* R6's value carries its sub-register number in bits 3:0 (stock RF init window, 2.071 s). */
	static const uint32_t R6[] = {0x026060, 0x001151, 0x00F252, 0x0E0004, 0x0E0005, 0x0E0006, 0x0E0007};
	unsigned int n = 0;

	if (S68)
		return init_telegrams_s68(slots);
	slots[n++] = (struct hal_rf_init_telegram){0u << 3 | 1, 3};        /* R1 = 0 */
	slots[n++] = (struct hal_rf_init_telegram){0x000008u << 3 | 5, 3}; /* R5 */
	for (unsigned int i = 0; i < 3; i++)
		slots[n++] = (struct hal_rf_init_telegram){R6[i] << 3 | 6, 3};
	for (unsigned int i = 0; i < (am_loop_set ? HAL_RF_AM_LOOP_PAIRS : 1u); i++) {
		uint32_t t = R6[3 + i] << 3 | 6;

		/* Sub-register 4 takes the fourth pair, 5-7 the first three (stock A0B20A22; traced). */
		const uint16_t *pair = am_loop[(i + 3u) % HAL_RF_AM_LOOP_PAIRS];

		if (am_loop_set)
			t |= (uint32_t)(pair[0] & 0x3Fu) << 11 | (uint32_t)(pair[1] & 7u) << 17;
		slots[n++] = (struct hal_rf_init_telegram){t, 3};
	}
	slots[n++] = (struct hal_rf_init_telegram){7u, 1}; /* R7 = 0 */
	return n;
}

int hal_rf_board_init(void) {
	int ret;

	hal_gpio_config(FW89_GPIO_RF_FE_CTR_GSM, HAL_GPIO_OUT_ALT(0));
	hal_gpio_config(FW89_GPIO_RF_FE_CTR_DCS, HAL_GPIO_OUT_ALT(0));
	hal_gpio_config(FW89_GPIO_RF_BAND_SW, HAL_GPIO_OUT_ALT(0));
	hal_gpio_config(RF_STR0_PIN, HAL_GPIO_OUT_ALT(0));
	hal_gpio_config(FW89_GPIO_PM_RF2_EN, HAL_GPIO_MANUAL | HAL_GPIO_OUTPUT | HAL_GPIO_HIGH);

	/* The stock's whole values per PMIC type (fact 3, doc/hw/pmic.md fact 28). */
	ret = hal_pmic_init();
	if (ret == 0)
		ret = hal_pmic_rf_supplies_on();
	hal_udelay(1000);
	if (ret < 0)
		hal_rf_board_stop();
	return ret;
}

void hal_rf_board_stop(void) {
	hal_gpio_write(FW89_GPIO_PM_RF2_EN, false);
}
