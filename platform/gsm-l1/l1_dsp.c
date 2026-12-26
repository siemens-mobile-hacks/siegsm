/* SPDX-License-Identifier: MIT */
/*
 * The DSP's GSM firmware on pipe 0 (doc/hw/gsm-l1-dsp.md): the set-up after BRANCH, the commands
 * the scheduler sends from the frame interrupt, and the results in the shared RAM.
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include <siegsm/port/log.h>

#include "l1_agc.h"
#include "l1_internal.h"
#include "l1_modu_cal.h"

#define FCCH_SENTINEL 0xA500u
#define SCH_SENTINEL  0x5A00u
#define FLAGS_FCCH    0x0018u /* COM_STATUS bits 3 and 4: the FCCH job busy */
#define FLAG_SCH      0x0008u /* bit 3: the SCH job busy */

int l1_dsp_cmd(uint16_t id, const uint16_t *params, size_t n) {
	return l1hw_dsp_command(L1HW_DSP_PIPE_RESERVED, id, params, n);
}

int l1_dsp_send(uint16_t id, const uint16_t *params, size_t n) {
	return l1hw_dsp_irq_send(L1HW_DSP_PIPE_RESERVED, id, params, n);
}

bool l1_dsp_pending(void) {
	return l1hw_dsp_irq_pending(L1HW_DSP_PIPE_RESERVED);
}

int l1_dsp_reply(void) {
	return l1hw_dsp_irq_reply(L1HW_DSP_PIPE_RESERVED);
}

/* ---- ciphering (gsm-l1-dsp.md fact 9): CIPH_KEY on pipe 2, in the interrupt's turn ---- */

static struct {
	bool pending;
	uint8_t mode; /* the A5 algorithm number, 1..3; 0: off */
	uint8_t key[GSM_L1_KEY_BYTES];
	uint8_t len;
} cipher;

void l1_cipher_key(uint8_t algo, const uint8_t key[GSM_L1_KEY_BYTES], uint8_t len) {
	cipher.mode = algo;
	cipher.len = len;
	memcpy(cipher.key, key, GSM_L1_KEY_BYTES);
	cipher.pending = true;
}

/*
 * Sends the pending key once the DSP is idle on pipe 2 (shared with the PCM configuration):
 * true when nothing is pending any more. The words go out as CKEY3 = Kc[6..7] down to CKEY0 =
 * Kc[0..1], then CKEY4-7 repeating CKEY3-0, the stock's order (gsm-l1-dsp.md facts 9 and 44).
 */
bool l1_cipher_poll(void) {
	uint16_t params[11];

	if (!cipher.pending)
		return true;
	if (l1hw_dsp_irq_pending(L1HW_DSP_PIPE_PCM))
		return false;
	params[0] = 3; /* SWITCH: mode and key */
	params[1] = cipher.mode; /* CIPH: the A5 algorithm's number; the stock sends 1 for A5/1 */
	params[2] = 0;
	for (unsigned int i = 0; i < 8; i++) {
		unsigned int byte = i < 4 ? 2 * (3 - i) : 2 * (7 - i);

		if (i >= 4 && cipher.len > 8)
			byte += 8;
		params[3 + i] = (uint16_t)(cipher.key[byte] << 8 | cipher.key[byte + 1]);
	}
	if (l1hw_dsp_irq_send(L1HW_DSP_PIPE_PCM, L1_CMD_CIPH_KEY, params, 11) < 0)
		return false;
	cipher.pending = false;
	return true;
}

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
static uint8_t modu[L1_MODU_SIZE];
static const uint16_t RF_ADAPT[] = {0, 0x0599, 1, 0x0010, 0, 0xFB8C};

static const struct {
	uint16_t params[27];
	uint8_t n;
} PROFILES[] = {
	{{0, 0x10, 2, 0x14F5, 0, 0x14F5, 0x4C2C, 0x10, 2, 0x14F5, 0, 0x14F5, 0x4C2C}, 13},
	{{2, 0x0C, 3, 0x0B86, 0x0BAE, 0x0BEA, 0x2BF2, 0x0C, 3, 0x0B86, 0x0BAE, 0x0BEA, 0x2BF2}, 13},
	{{1, 0x10, 2, 0x14F5, 0, 0x14F5, 0x4C2C, 0x10, 2, 0x14F5, 0, 0x14F5, 0x4C2C}, 13},
	{{3, 0, 0x1026, 0x1026, 0x115E, 0x10FE}, 6},
	{{3, 1, 0x12A2, 0x12A2, 0x0951, 0x12A2, 0x12A2, 0x0951, 0x10FE}, 9},
	{{3, 2, 0x0074, 0x0217, 0x0072, 0x0235, 0x006B, 0x0208, 0x0067, 0x0240}, 10},
	{{3, 3, 0x0062, 0x01DA, 0x005D, 0x0201, 0x0053, 0x0282, 0x004D, 0x01FC}, 10},
	{{3, 4, 0x0025, 0x011D, 0x0024, 0x012F, 0x0020, 0x00E0}, 8},
	{{3, 5, 0x001C, 0x00F0, 0x001A, 0x0104, 0x0017, 0x010A}, 8},
	{{3, 6, 0x00D4}, 3},
	{{3, 7, 0, 0, 0}, 5},
	{{3, 8, 0x1635, 0x1B6C, 0x209E, 0x1644, 0x1B6C, 0x203A, 0x1644, 0x1AC2, 0x1EAF, 0x164E,
	  0x19FA, 0x1E05, 0x16DA, 0x19FA, 0x1D1F, 0x16DA, 0x199B, 0x1C61, 0x16F8, 0x1919, 0x1B26,
	  0x1734, 0x18F1, 0x1A40, 0x5B68}, 27},
	{{3, 9, 0x0B18, 0x0C8A, 0x0D8E, 0x0B22, 0x0C8A, 0x0D6B, 0x0B2C, 0x0C80, 0x0D0C, 0x0B36,
	  0x0C80, 0x0CC6, 0x0B54, 0x0C80, 0x0C85, 0x0B68, 0x0C80, 0x0C6C, 0x2CEC}, 21},
};

static uint8_t modu_band; /* the last MODU_INIT's */

int l1_dsp_setup(void) {
	static const uint16_t scal[] = {0x2000, 0x2000};
	const uint16_t on = 1;
	uint16_t modu_first[L1_MODU_WORDS];
	struct l1_agc_src src;
	int ret;

	ret = l1hw_dsp_power_hold();
	if (ret < 0)
		return ret;
	static const uint16_t id = L1_MODU_BLOCK_ID; /* never inline: 24 bytes */

	l1_find_blocks(&id, 1u, &src, NULL);
	ret = l1_modu_check(&src);
	if (ret < 0) {
		siegsm_log(SIEGSM_LOG_ERR, "gsm-l1: EELITE %u unusable (%d), no modulator\n", L1_MODU_BLOCK_ID, ret);
		goto fail;
	}
	memcpy(modu, src.data, sizeof(modu));
	l1_modu_params(modu, 0u, false, l1hw_rf_tx_layout(), modu_first);
	for (unsigned int i = 0; i < sizeof(PROFILES) / sizeof(PROFILES[0]) && ret == 0; i++)
		ret = l1_dsp_cmd(L1_CMD_DEC_INIT, PROFILES[i].params, PROFILES[i].n);
	if (ret == 0)
		ret = l1_dsp_cmd(L1_CMD_MODU_INIT, modu_first, 9);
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
		uint16_t again[L1_MODU_WORDS];

		l1_modu_params(modu, 0u, true, l1hw_rf_tx_layout(), again);
		modu_band = 0;
		ret = l1_dsp_cmd(L1_CMD_MODU_INIT, again, L1_MODU_WORDS);
	}
	if (ret == 0)
		ret = l1_dsp_cmd(L1_CMD_IDLE, NULL, 0);
#ifndef L1_NO_DSET_SCAL
	if (ret == 0)
		ret = l1hw_dsp_command(L1HW_DSP_PIPE_CONFIG, L1_CMD_DSET_SCAL, scal, 2);
#endif
	(void)scal;
	if (ret < 0)
		goto fail;
	l1_dsp_mon_index(0);
	l1hw_dsp_shared_fill(L1_W_MON_VALUES, UINT16_MAX, 8);
	return 0;
fail:
	l1hw_dsp_power_release();
	return ret;
}

/*
 * After BB_OFF the stock sends MODU_INIT again before it transmits (T-EL71-IDLE: BB_OFF at
 * 8.0259 s, BB_OFF at 8.0351 s, MODU_INIT at 8.0444 s, two frames apart, then its first receive
 * at 8.0536 s), and its DSP's status word goes 0x0001, then 0x03xx from then on: the transmit
 * path is armed by that second MODU_INIT. The I/Q swaps are not repeated there (they followed
 * the start-up's MODU_INIT only). l1_dsp_rearm_modulator() queues the two for the frame
 * interrupt, l1_dsp_setup_poll() sends them in turn once the pipe is free (true when done).
 */
static const struct {
	uint16_t id;
	uint8_t n;
} REARM[] = {
	{L1_CMD_BB_OFF, 0},
	{L1_CMD_MODU_INIT, L1_MODU_WORDS},
};
static uint16_t rearm_modu[L1_MODU_WORDS]; /* MODU_INIT for the cell's band (the stock's hook A0BADF62) */

static uint8_t rearm_step; /* 0: nothing; 1..: the delay, then the commands */
static const uint8_t REARM_DELAY = 3; /* the stock leaves two frames before its next receive */

static void rearm(unsigned int band, unsigned int step) {
	l1_modu_params(modu, band, true, l1hw_rf_tx_layout(), rearm_modu);
	modu_band = (uint8_t)band;
	rearm_step = (uint8_t)step;
}

void l1_dsp_rearm_modulator(unsigned int band) {
	rearm(band, 1);
}

void l1_dsp_modulator_band(unsigned int band) {
	if (!rearm_step && band != modu_band)
		rearm(band, REARM_DELAY + 3u); /* the MODU_INIT alone */
}

bool l1_dsp_setup_poll(void) {
	unsigned int step, cmd;

	if (rearm_step == 0)
		return true;
	if (rearm_step <= REARM_DELAY) {
		rearm_step++;
		return false;
	}
	/* Steps alternate between a command and the frame the stock leaves after it. */
	step = rearm_step - REARM_DELAY - 1u;
	if (step >= 2u * (sizeof(REARM) / sizeof(REARM[0]))) {
		rearm_step = 0;
		return true;
	}
	if (step & 1u) {
		rearm_step++;
		return false;
	}
	cmd = step >> 1;
	if (l1_dsp_pending())
		return false;
	if (l1_dsp_send(REARM[cmd].id, cmd == 1u ? rearm_modu : NULL, REARM[cmd].n) == 0)
		rearm_step++;
	return false;
}

void l1_dsp_release(void) {
	l1hw_dsp_power_release();
}

void l1_dsp_sleep(void) {
	(void)l1_dsp_cmd(L1_CMD_BB_OFF, NULL, 0);
	(void)l1_dsp_cmd(L1_CMD_IDLE, NULL, 0);
}

void l1_dsp_rx_reference(uint16_t state) {
	l1hw_dsp_shared_set(L1_W_RX_REFERENCE, state);
}

/* ---- results ---- */

void l1_dsp_fcch_arm(void) {
	for (unsigned int i = 0; i < 5; i++)
		l1hw_dsp_shared_set(L1_W_FCCH_RESULT + i, (uint16_t)(FCCH_SENTINEL + i));
}

/* Ready once the DSP's job is over (COM_STATUS bits 3 and 4 clear, gsm-l1-dsp.md fact 12). */
bool l1_dsp_fcch_done(uint16_t out[5]) {
	if ((l1hw_dsp_flags() & FLAGS_FCCH) != 0)
		return false;
	if (l1hw_dsp_shared_get(L1_W_FCCH_RESULT) == FCCH_SENTINEL)
		return false;
	l1hw_dsp_shared_read(L1_W_FCCH_RESULT, out, 5);
	return true;
}

/* EL71 A0A754C6: with bit 4 still set the burst is found and only its frequency is being measured. */
bool l1_dsp_fcch_position(uint16_t *start) {
	uint16_t flags = l1hw_dsp_flags(), result[2];

	if (flags & FLAG_SCH)
		return false;
	l1hw_dsp_shared_read(L1_W_FCCH_RESULT, result, 2);
	*start = result[1];
	return result[1] != FCCH_SENTINEL + 1u &&
	       ((flags & FLAGS_FCCH) != 0 || result[0] == 1 || result[0] == 2 || result[0] == 4);
}

bool l1_dsp_sch_busy(void) {
	return (l1hw_dsp_flags() & FLAG_SCH) != 0;
}

void l1_dsp_sch_arm(void) {
	for (unsigned int i = 0; i < 4; i++)
		l1hw_dsp_shared_set(L1_W_SCH_RESULT + i, (uint16_t)(SCH_SENTINEL + i));
}

bool l1_dsp_sch_done(uint16_t out[4], int16_t *position) {
	if (l1_dsp_sch_busy())
		return false;
	l1hw_dsp_shared_read(L1_W_SCH_RESULT, out, 4);
	if (out[0] == SCH_SENTINEL)
		return false;
	*position = (int16_t)l1hw_dsp_shared_get(L1_W_SCH_POSITION);
	return true;
}

/*
 * The frame's handshake on word 0xC0 (gsm-l1-dsp.md fact 22), the monitor's first slot: the DSP
 * writes its per-frame result there at its frame task, and the stock's layer 1 marks it taken at
 * the next frame start with bit 15 set and the rest as it was. l1_dsp_camp_level() does the same
 * for the monitor results at the mid-frame interrupt.
 */
void l1_dsp_frame_ack(void) {
	uint16_t status = l1hw_dsp_shared_get(L1_W_FRAME_STATUS);

	if (status != UINT16_MAX && (status & 0x8000u) == 0)
		l1hw_dsp_shared_set(L1_W_FRAME_STATUS, status | 0x8000u);
}

void l1_dsp_mon_index(unsigned int index) {
	l1hw_dsp_shared_set(L1_W_MON_INDEX, (uint16_t)index);
}

unsigned int l1_dsp_mon_next(void) {
	return l1hw_dsp_shared_get(L1_W_MON_INDEX);
}

/* Serving and neighbour results share the idle handshake (gsm-l1-dsp.md fact 14).
 * The scan below has its own signed samples and empty marker. */
int16_t l1_dsp_camp_level(unsigned int region) {
	uint16_t raw = l1hw_dsp_shared_get(L1_W_MON_VALUES + region);

	if (raw == 0xff80u)
		return 0;
	if (raw & 0x8000u)
		return L1_LEVEL_NONE;
	l1hw_dsp_shared_set(L1_W_MON_VALUES + region, raw | 0x8000u);
	return (int16_t)(raw >> 2);
}

int16_t l1_dsp_mon_level(unsigned int monitor) {
	uint16_t raw = l1hw_dsp_shared_get(L1_W_MON_VALUES + monitor);

	if (raw == UINT16_MAX)
		return L1_LEVEL_NONE;
	l1hw_dsp_shared_set(L1_W_MON_VALUES + monitor, UINT16_MAX);
	/* The level in dB times four; 0xFF80 is "nothing received" and negatives are kept. */
	if (raw == 0xFF80u)
		return 0;
	return (int16_t)raw >= 0 ? (int16_t)(raw >> 2) : (int16_t)raw;
}

/* ---- the access burst and the blocks ---- */

/* In the stock's order (T-EL71-IDLE 8.0859 s): the type word last is the request. */
void l1_dsp_rach_words(uint8_t ra, uint8_t bsic) {
	l1hw_dsp_shared_set(L1_W_RACH + 3, ra);
	l1hw_dsp_shared_set(L1_W_RACH + 4, bsic);
	l1hw_dsp_shared_set(L1_W_RACH + 1, 0);
	l1hw_dsp_shared_set(L1_W_RACH + 2, 0);
	l1hw_dsp_shared_set(L1_W_RACH, 1);
}

void l1_dsp_ptcch_burst(uint8_t bsic, bool wide) {
	l1hw_dsp_shared_set(L1_W_RACH + 3, wide ? 0x7FFu : 0x7Fu);
	l1hw_dsp_shared_set(L1_W_RACH + 4, bsic);
	l1hw_dsp_shared_set(L1_W_RACH + 1, 0);
	l1hw_dsp_shared_set(L1_W_RACH + 2, 0);
	l1hw_dsp_shared_set(L1_W_RACH, wide ? 2u : 1u);
}

/* The stock copies the block in from the last word to the first (A062C6AC, T-EL71-IDLE 8.3998 s):
 * the DSP takes word 0xCD as the request and copies the block when it changes, so it goes last. */
void l1_dsp_ul_block(const uint8_t block[GSM_L1_BLOCK_BYTES]) {
	uint16_t words[12];

	for (unsigned int i = 0; i < 12; i++)
		words[i] = (uint16_t)(block[2 * i] | (2 * i + 1 < 23 ? block[2 * i + 1] << 8 : 0));
	for (unsigned int i = 12; i-- > 0;)
		l1hw_dsp_shared_set(L1_W_UL_BLOCK + i, words[i]);
}

/* Control block error count precedes its result word (DSP fact 55).
 * L1CTL has one byte. Saturate before handing the buffer back to the DSP. */
static uint8_t block_errors(unsigned int status) {
	uint16_t n = l1hw_dsp_shared_get(status - 1u);
	return n > UINT8_MAX ? UINT8_MAX : (uint8_t)n;
}

bool l1_dsp_dl_early(unsigned int bursts) {
	if (l1hw_dsp_flags() & 0x0020u)
		return false;
	return (l1hw_dsp_shared_get(L1_W_DL_STATUS) & 0x0Fu) == (bursts == 1u ? L1_DL_EARLY1 : L1_DL_SUSPECT);
}

bool l1_dsp_dl_block(uint8_t block[GSM_L1_BLOCK_BYTES], unsigned int *status,
                     uint8_t *errors) {
	uint16_t words[12];
	unsigned int st = l1hw_dsp_shared_get(L1_W_DL_STATUS);

	*status = st;
	/* A completed CRC failure is a loss indication. The busy state (6) also
	 * has bit 1 set, so check the whole low nibble before consuming it. */
	if ((st & 0x0Fu) == L1_DL_FAILED) {
		*errors = block_errors(L1_W_DL_STATUS);
		memset(block, 0, GSM_L1_BLOCK_BYTES);
		l1hw_dsp_shared_set(L1_W_DL_STATUS, (uint16_t)((st & ~0x0Fu) | L1_DL_TAKEN));
		return true;
	}
	if ((st & 0x0Fu) != L1_DL_NEW && (st & 0x0Fu) != L1_DL_SUSPECT && (st & 0x0Fu) != L1_DL_EARLY1)
		return false;
	*errors = block_errors(L1_W_DL_STATUS);
	l1hw_dsp_shared_read(L1_W_DL_BLOCK, words, 12);
	for (unsigned int i = 0; i < 12; i++) {
		block[2 * i] = (uint8_t)words[i];
		if (2 * i + 1 < 23)
			block[2 * i + 1] = (uint8_t)(words[i] >> 8);
	}
	l1hw_dsp_shared_set(L1_W_DL_STATUS, (uint16_t)((st & ~0x0Fu) | L1_DL_TAKEN));
	return true;
}

/* ---- receive and transmit ---- */

/*
 * The frame a CCH command is for, in words 2-4 before it: FN mod 104, T3 and T1 (FN div 1326, 11
 * bits). The stock keeps the three (A8EA29DE, A8EA29E6, A8EA29E2) frame by frame
 * (A0983DEC) and writes them with every CCH_RX and CCH_TX of its dedicated mode and its TCH_26
 * (dsp_start_cch_tx A0A74F04, dsp_start_tch26 A0A74FDC; T-EL71-IDLE: 0x27 0x16 before the
 * receive of the frame 1807's block), not with the idle mode's receives nor its other commands.
 * Without them the DSP takes CCH_TX but builds the block's first burst from an empty copy
 * (gsm-l1-dsp.md fact 17); the DSP's cipher unit takes its frame count from them too (A5/1-3:
 * T1, T3 and T2 from FN mod 104), so a constant T1 keys every ciphered block for another frame.
 */
static void l1_dsp_frame(uint32_t fn) {
	l1hw_dsp_shared_set(2, (uint16_t)(fn % 104u));
	l1hw_dsp_shared_set(3, (uint16_t)(fn % 51u));
	l1hw_dsp_shared_set(4, (uint16_t)((fn / 1326u) % 2048u));
}

int l1_dsp_cch_rx(unsigned int tsc, enum l1_blk_class cls, uint32_t fn) {
	static const uint16_t UNK[][4] = {
		{0, 0, 0, 0},
		{7, 0, 1, 1},
		{7, 0, 2, 3},
		{7, 0, 3, 0},
		{7, 0, 4, 4},
	};
	const uint16_t *u = UNK[cls];
	uint16_t params[7];

	/* CIPH, TSC, EARLY (2: sync on the first burst of the block), UNK3, UNK4, UNK5, UNK6. The
	 * stock's CIPH is always 0xFFFF (dsp_start_cch_rx A0A74EAC): a channel is ciphered by its
	 * CIPH_KEY alone, and the paging and broadcast blocks read plain while that is in force. */
	params[0] = 0xFFFFu;
	params[1] = (uint16_t)tsc;
	params[2] = 2;
	memcpy(params + 3, u, 4 * sizeof(uint16_t));
	l1_dsp_frame(fn);
	return l1_dsp_send(L1_CMD_CCH_RX, params, 7);
}

/* CIPH, TSC: the stock's two parameters before every uplink block; CIPH as for the receive. */
int l1_dsp_cch_tx(unsigned int tsc, uint32_t fn) {
	uint16_t params[2];

	params[0] = 0xFFFFu;
	params[1] = (uint16_t)tsc;
	l1_dsp_frame(fn);
	return l1_dsp_send(L1_CMD_CCH_TX, params, 2);
}

/* ---- the traffic channel (gsm-l1-dsp.md facts 34-37) ---- */

/*
 * Non-AMR TCH_26 (gsm-l1-dsp.md facts 34, 50, 57 and 59): CHT, CIPH,
 * TSC, 3, TN, 4, subchannel (zero for full rate), then five zero words, after words 2-4 and
 * with words 0x18A and 0x18B cleared. The stock sends it right after BB_OFF.
 */
int l1_dsp_tch26(unsigned int tn, unsigned int tsc, uint32_t fn, uint8_t type, uint8_t sub) {
	uint16_t params[12] = {type, 0xFFFFu, (uint16_t)tsc, 3, (uint16_t)tn, 4, sub, 0, 0, 0, 0, 0};

	l1_dsp_frame(fn);
	l1hw_dsp_shared_set(0x18Au, 0);
	l1hw_dsp_shared_set(0x18Bu, 0);
	return l1_dsp_send(L1_CMD_TCH_26, params, 12);
}

void l1_dsp_tch_ul(const uint8_t block[GSM_L1_BLOCK_BYTES], unsigned int base) {
	uint16_t words[12];

	for (unsigned int i = 0; i < 12; i++)
		words[i] = (uint16_t)(block[2 * i] | (2 * i + 1 < 23 ? block[2 * i + 1] << 8 : 0));
	for (unsigned int i = 12; i-- > 0;)
		l1hw_dsp_shared_set(base + i, words[i]);
}

void l1_dsp_tch_facch_go(void) {
	l1hw_dsp_shared_set(L1_W_TCH_UL_GO, 1);
}

int l1_dsp_tch_dl(uint8_t block[GSM_L1_BLOCK_BYTES], bool facch, uint16_t *errors) {
	unsigned int status = facch ? L1_W_TCH_DL_FACCH : L1_W_TCH_DL_SACCH;
	uint16_t words[12];

	if (facch && !l1hw_dsp_shared_get(L1_W_TCH_FACCH_PRESENT)) {
		/* A0BAE070 completes a speech-only opportunity too. */
		l1hw_dsp_shared_set(status, 3);
		return 0;
	}
	uint16_t result = l1hw_dsp_shared_get(status);
	if (result == 2) {
		*errors = l1hw_dsp_shared_get(status - 1u);
		l1hw_dsp_shared_set(status, 3);
		return -EBADMSG;
	}
	if (result > 1)
		return 0;
	*errors = l1hw_dsp_shared_get(status - 1u);
	l1hw_dsp_shared_read(status + 1, words, 12);
	for (unsigned int i = 0; i < GSM_L1_BLOCK_BYTES; i++)
		block[i] = (uint8_t)(words[i / 2] >> (8u * (i & 1u)));
	l1hw_dsp_shared_set(status, 3);
	return 1;
}

/* ---- the packet channel (gsm-l1-dsp.md facts 38-43): channel 0 of the DSP's four ---- */

#define W_PDCH_BUFFERS 0x42Au /* eight buffer offsets, 0xD0 words apart */
#define W_PDCH_247     0x247u
#define W_PDCH_RX      0x243u /* per channel: its timeslot of the assignment, 0xFFFF unused */
#define W_PTCCH        0x24Du /* 0 and 1: the PTCCH's block is good; then its octets */
#define W_PDCH_UL      0x26Au /* per channel, 0x52 words apart: the type, then the block */
#define W_PDCH_UL_ON   0x56Au /* per channel: the channel's number when its uplink record is set */
#define W_PDCH_DL      0x3B2u /* per channel, 0x1E words apart: bit errors, status, coding, the block */
#define PDCH_CHANNELS  4u
#define CS4_ERRORS     60u /* A0B20204: CS-4 has no code to count them by */
#define UL_CONTROL     6u
#define UL_ACCESS_8    4u /* A0B2002E, A0B20056: four access bursts of 8 or 11 bits */
#define UL_ACCESS_11   5u

void l1_dsp_ptcch_clear(void) {
	l1hw_dsp_shared_set(W_PTCCH, 0xFFFFu);
}

bool l1_dsp_ptcch_octet(unsigned int index, uint8_t *octet) {
	if (l1hw_dsp_shared_get(W_PTCCH) > 1u)
		return false;
	*octet = (uint8_t)(l1hw_dsp_shared_get(W_PTCCH + 1u + index / 2u) >> (8u * (index & 1u)));
	return true;
}

/* As the stock's dsp_start_pdch (A0B1FDEA) for one timeslot of GPRS: the frame of the first block
 * in words 2-4 (FN mod 104, T3, T1), the buffer offsets, then TSC, mode 0 (GPRS), 0, the four
 * channels' USF (8: none; 0xFFFF: the channel unused), 0, 0. */
int l1_dsp_pdch(unsigned int tsc, unsigned int usf, uint32_t fn) {
	uint16_t params[9] = {(uint16_t)tsc, 0, 0, (uint16_t)usf, 0xFFFFu, 0xFFFFu, 0xFFFFu, 0, 0};
	int ret;

	l1hw_dsp_shared_set(2, (uint16_t)(fn % 104u));
	l1hw_dsp_shared_set(3, (uint16_t)(fn % 51u));
	l1hw_dsp_shared_set(4, (uint16_t)((fn / 1326u) % 2048u));
	for (unsigned int i = 0; i < 8u; i++)
		l1hw_dsp_shared_set(W_PDCH_BUFFERS + i, (uint16_t)((0xA1u + i) * 0xD0u));
	l1hw_dsp_shared_set(W_PDCH_DL + 1u, 0x8000u); /* nothing received yet */
	ret = l1_dsp_send(L1_CMD_PDCH, params, 9);
	if (ret == 0)
		l1hw_dsp_shared_set(W_PDCH_247, 0xFFFFu);
	return ret;
}

/* EL71 A0B1FF84. The DSP selects a dynamic data channel from the USF. */
bool l1_dsp_pdch_ul_selected(void) {
	return l1hw_dsp_shared_get(W_PDCH_UL_ON) != 0xFFFFu;
}

void l1_dsp_pdch_ul(const uint8_t *block, uint8_t len, bool control) {
	for (unsigned int n = 0; n < PDCH_CHANNELS; n++)
		l1hw_dsp_shared_set(W_PDCH_UL + 0x52u * n, 0xFFFFu);
	if (block && len <= GSM_L1_PDCH_ACCESS_MAX) {
		control = true;
		l1hw_dsp_shared_set(W_PDCH_UL + 1u, 0); /* the training sequence */
		l1hw_dsp_shared_set(W_PDCH_UL + 2u, 0); /* the advance the window is moved by */
		l1hw_dsp_shared_set(W_PDCH_UL + 3u, len == 1u ? block[0] : (uint16_t)(block[0] | (block[1] & 7u) << 8));
		l1hw_dsp_shared_set(W_PDCH_UL + 4u, l1.bsic & 0x3Fu);
		l1hw_dsp_shared_set(W_PDCH_UL, len == 1u ? UL_ACCESS_8 : UL_ACCESS_11);
	} else if (block) {
		l1hw_dsp_shared_set(W_PDCH_UL, control ? UL_CONTROL : (unsigned int)gsm_l1_pdch_coding(len));
		for (unsigned int i = (len + 1u) / 2u; i-- > 0;) {
			uint16_t word = block[2 * i];
			if (2 * i + 1 < len)
				word |= (uint16_t)block[2 * i + 1] << 8;
			l1hw_dsp_shared_set(W_PDCH_UL + 1u + i, word);
		}
	}
	for (unsigned int n = 0; n < PDCH_CHANNELS; n++) {
		if (n || !block || control)
			l1hw_dsp_shared_set(W_PDCH_UL_ON + n, n == 0 && block ? 0u : 0xFFFFu);
		l1hw_dsp_shared_set(W_PDCH_RX + n, n == 0 ? 0u : 0xFFFFu);
	}
}

/* The status word: bit 15 the ARM's "taken"; for CS-1 0 and 1 are a good block (A0B2023A); the
 * coding word: bits 1:0 the coding scheme, bit 4 a block the DSP made up itself. */
bool l1_dsp_pdch_dl(uint8_t block[GSM_L1_PDCH_MAX], uint8_t *len, bool *good, bool *data,
                    uint16_t *errors) {
	uint16_t status = l1hw_dsp_shared_get(W_PDCH_DL + 1u);
	uint16_t coding;

	if (status & 0x8000u)
		return false;
	l1hw_dsp_shared_set(W_PDCH_DL + 1u, status | 0x8000u);
	coding = l1hw_dsp_shared_get(W_PDCH_DL + 2u);
	*good = status == 0 || (coding == 0 && status == 1) || (coding == 3 && status == 2);
	*len = gsm_l1_pdch_bytes(coding & 3u);
	*data = (coding & 0x10u) == 0;
	*errors = (coding & 0x1Fu) == 3u ? CS4_ERRORS : l1hw_dsp_shared_get(W_PDCH_DL) & 0x1FFu; /* A0B201EE */
	uint16_t words[GSM_L1_PDCH_MAX / 2];
	l1hw_dsp_shared_read(W_PDCH_DL + 3u, words, (*len + 1u) / 2u);
	for (unsigned int i = 0; i < *len; i++)
		block[i] = (uint8_t)(words[i / 2] >> (8 * (i & 1u)));
	return true;
}
