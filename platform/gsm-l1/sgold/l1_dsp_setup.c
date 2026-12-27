/* SPDX-License-Identifier: MIT */
/* The SGOLD's part of the DSP's GSM set-up (l1_dsp.c; gsm-l1-sgold.md, "The DSP's words and
 * commands"). */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_internal.h"
#include "l1_modu_cal.h"

/* The receiver's set-up (the name is the EL71's for its own of this kind), and two the PMB6270 alone
 * gets. */
#define CMD_RECEIVER 12u
#define CMD_PMB_1    33u
#define CMD_PMB_2    32u

void l1_dsp_rx_reference(uint16_t state) {
	(void)state; /* no such word on this chip */
}

#define MODU_DUMMY 5u

void l1_dsp_modu_params(const uint8_t modu[], unsigned int band, bool iq_setup, uint16_t params[]) {
	uint16_t words[L1_MODU_WORDS];

	l1_modu_params(modu, band, iq_setup, L1HW_RF_TX_EL71, words);
	/* CODON is as many bits earlier (l1_radio.c). */
	if (l1hw_rf_dummy_by_driver() && l1hw_rf_chip() == L1HW_RF_HD155155)
		words[MODU_DUMMY] = 0x2C;
	memcpy(params, words, L1_MODU_SENT * sizeof(words[0]));
}

int l1_dsp_chip_setup(const uint8_t modu[]) {
	static const uint16_t HITACHI[] = {0, 0x0599, 1, 0x0010, 0};
	static const uint16_t PMB[] = {0, 0x0333, 1, 0x0018, 0};
	static const uint16_t PMB_1[] = {0xE680, 0x000A, 1}, PMB_2[] = {0x000A, 0xE680, 1, 0x0018};
	bool pmb = l1hw_rf_chip() == L1HW_RF_PMB6270;
	const uint16_t on = 1;
	uint16_t first[L1_MODU_SENT], params[L1_MODU_SENT];

	l1_dsp_modu_params(modu, 0u, false, first);
	if (l1hw_rf_dummy_by_driver())
		first[MODU_DUMMY] = 0; /* its driver has not said yet */
	l1_dsp_modu_params(modu, 0u, true, params);

	const struct {
		uint16_t id;
		uint8_t n;
		bool wanted;
		const uint16_t *params;
	} steps[] = {
	        {L1_CMD_MODU_INIT, L1_MODU_SENT, true, first},
	        {CMD_RECEIVER, 5, true, pmb ? PMB : HITACHI},
	        {CMD_PMB_1, 3, pmb, PMB_1},
	        {L1_CMD_IDLE, 0, pmb, NULL},
	        {CMD_PMB_2, 4, pmb, PMB_2},
	        {L1_CMD_IDLE, 0, pmb, NULL},
	        {L1_CMD_IQ_SWAP_1, 1, true, &on},
	        {L1_CMD_IQ_SWAP_2, 1, true, &on},
	        {L1_CMD_MODU_INIT, L1_MODU_SENT, true, params},
	        {L1_CMD_IDLE, 0, true, NULL},
	};
	int ret = l1_dsp_profiles();

	for (unsigned int i = 0; i < sizeof(steps) / sizeof(steps[0]) && ret == 0; i++)
		if (steps[i].wanted)
			ret = l1_dsp_cmd(steps[i].id, steps[i].params, steps[i].n);
	return ret;
}

#define W_PDCH_SLOT 0xA7u
#define W_PDCH_SYNC 0xB2u

/* Before PDCH: every downlink record unused, no access burst waiting. */
void l1_dsp_chip_pdch(void) {
	l1hw_dsp_shared_set(W_PDCH_SYNC, 0);
	for (unsigned int n = 0; n < 4u; n++)
		l1hw_dsp_shared_set(L1_W_PDCH_UL + L1_PDCH_UL_WORDS * n, 0xFFFFu);
	l1hw_dsp_shared_set(W_PDCH_SLOT, 8);
}
