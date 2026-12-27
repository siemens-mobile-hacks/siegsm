/* SPDX-License-Identifier: MIT */
/* The SGOLD2's part of the DSP's GSM set-up (l1_dsp.c). */
#include <stddef.h>
#include <stdint.h>

#include <siegsm/port/l1hw.h>

#include "l1_internal.h"
#include "l1_modu_cal.h"

#define L1_CMD_DSET_SCAL 41u /* pipe 1: the audio start's scaling (dsp-audio-el71.md fact 1) */

/*
 * The stock's GSM set-up after BRANCH (gsm-l1-dsp.md fact 3), all on pipe 0: the decoder's
 * profiles (DEC_INIT, the DSP's channel modes and their equaliser tables, as the bsp carries them
 * from the stock's dsp_channel_decoder_init_profiles), MODU_INIT, RF_ADAPT with its sixth
 * parameter, the receiver reference 0x57A at its start-up value, IDLE, the I/Q swaps, MODU_INIT again
 * with IQ_SETUP = 1, IDLE. Then DSET_SCAL as the audio start sends it (3.36 s, before the
 * stock's first BCCH read): the baseband's scaling, which the equaliser's soft output shift is
 * chosen against.
 *
 * MODU_INIT's words are the phone's own, from EELITE 65 (l1_modu_cal.h; the stock's dsp_modu_init
 * reads that block, and stops outside service mode when it is missing or has another version or
 * size). The I/Q offset pair is the band's: band 0 at the set-up, as the stock's; after a search
 * the pair of the cell found (l1_dsp_rearm_modulator()).
 */
static const uint16_t RF_ADAPT[] = {0, 0x0599, 1, 0x0010, 0, 0xFB8C};


void l1_dsp_rx_reference(uint16_t state) {
	l1hw_dsp_shared_set(L1_W_RX_REFERENCE, state);
}

void l1_dsp_modu_params(const uint8_t modu[], unsigned int band, bool iq_setup, uint16_t params[]) {
	l1_modu_params(modu, band, iq_setup, l1hw_rf_tx_layout(), params);
}

int l1_dsp_chip_setup(const uint8_t modu[]) {
	static const uint16_t scal[] = {0x2000, 0x2000};
	const uint16_t on = 1;
	uint16_t params[L1_MODU_SENT];
	int ret = l1_dsp_profiles();

	if (ret == 0) {
		l1_dsp_modu_params(modu, 0u, false, params);
		ret = l1_dsp_cmd(L1_CMD_MODU_INIT, params, L1_MODU_SENT);
	}
	if (ret == 0)
		ret = l1_dsp_cmd(L1_CMD_RF_ADAPT, RF_ADAPT, 6);
	if (ret == 0) {
		l1_dsp_rx_reference(0xC000);
		ret = l1_dsp_cmd(L1_CMD_IDLE, NULL, 0);
	}
	if (ret == 0)
		ret = l1_dsp_cmd(L1_CMD_IQ_SWAP_1, &on, 1);
	if (ret == 0)
		ret = l1_dsp_cmd(L1_CMD_IQ_SWAP_2, &on, 1);
	if (ret == 0) {
		l1_dsp_modu_params(modu, 0u, true, params);
		ret = l1_dsp_cmd(L1_CMD_MODU_INIT, params, L1_MODU_SENT);
	}
	if (ret == 0)
		ret = l1_dsp_cmd(L1_CMD_IDLE, NULL, 0);
#ifndef L1_NO_DSET_SCAL
	if (ret == 0)
		ret = l1hw_dsp_command(L1HW_DSP_PIPE_CONFIG, L1_CMD_DSET_SCAL, scal, 2);
#endif
	(void)scal;
	return ret;
}

#define W_PDCH_BUFFERS 0x42Au /* eight buffer offsets, 0xD0 words apart */

void l1_dsp_chip_pdch(void) {
	for (unsigned int i = 0; i < 8u; i++)
		l1hw_dsp_shared_set(W_PDCH_BUFFERS + i, (uint16_t)((0xA1u + i) * 0xD0u));
}
