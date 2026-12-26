/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <string.h>

#include <siegsm/port/l1hw.h>

#include "l1_internal.h"
#include "l1_modu_cal.h"

/* EL71 DSP shared RAM, gsm-l1-dsp.md facts 41, 42, 47 and 48. */
enum { UL = 0x26a, DL = 0x3b2 };
static uint16_t ram[0x600];
struct l1_sched_state l1;

uint16_t l1hw_dsp_shared_get(unsigned int word) {
	return ram[word];
}

void l1hw_dsp_shared_set(unsigned int word, uint16_t value) {
	ram[word] = value;
}

void l1hw_dsp_shared_read(unsigned int word, uint16_t *dst, size_t n) {
	memcpy(dst, ram + word, n * sizeof(*dst));
}

static struct {
	bool pending;
	unsigned int sent;
	uint16_t id, params[L1_MODU_WORDS];
} pipe;

enum l1hw_rf_tx_layout l1hw_rf_tx_layout(void) { return L1HW_RF_TX_EL71; }
bool l1hw_dsp_irq_pending(enum l1hw_dsp_pipe p) { (void)p; return pipe.pending; }
int l1hw_dsp_irq_send(enum l1hw_dsp_pipe p, uint16_t id, const uint16_t *params, size_t n) {
	(void)p;
	assert(!pipe.pending && n <= L1_MODU_WORDS);
	pipe.id = id;
	if (n)
		memcpy(pipe.params, params, n * sizeof(*params));
	pipe.sent++;
	return 0;
}

/* The modulator's values follow the band sent on: behind the BB_OFF that ends the cell's receive,
 * once for each change, with nothing else sent until the DSP has them. */
static void check_modulator_band(void) {
	l1_dsp_modulator_band(GSM_L1_BAND_GSM900);
	assert(l1_dsp_setup_poll() && !pipe.sent);

	pipe.pending = true;
	l1_dsp_modulator_band(GSM_L1_BAND_DCS1800);
	assert(!l1_dsp_setup_poll() && !pipe.sent);
	pipe.pending = false;
	l1_dsp_modulator_band(GSM_L1_BAND_DCS1800);
	assert(!l1_dsp_setup_poll() && pipe.sent == 1 && pipe.id == L1_CMD_MODU_INIT && pipe.params[6] == 1);
	unsigned int frames = 0;
	while (!l1_dsp_setup_poll())
		assert(++frames < 3);
	l1_dsp_modulator_band(GSM_L1_BAND_DCS1800);
	assert(l1_dsp_setup_poll() && pipe.sent == 1);

	/* Back on the cell. */
	l1_dsp_modulator_band(GSM_L1_BAND_GSM900);
	assert(!l1_dsp_setup_poll() && pipe.sent == 2);
	while (!l1_dsp_setup_poll())
		;
	/* A search sends BB_OFF and them again, whatever the band; a change meanwhile waits. */
	l1_dsp_rearm_modulator(GSM_L1_BAND_GSM900);
	do
		l1_dsp_modulator_band(GSM_L1_BAND_DCS1800);
	while (!l1_dsp_setup_poll());
	assert(pipe.sent == 4);
	l1_dsp_modulator_band(GSM_L1_BAND_DCS1800);
	assert(!l1_dsp_setup_poll() && pipe.sent == 5);
}

static void check_monitors(void) {
	for (unsigned int i = 0; i < 8; i++) {
		uint16_t *slot = &ram[L1_W_MON_VALUES + i];
		*slot = 0x1237;
		assert(l1_dsp_camp_level(i) == 0x48d);
		assert(*slot == 0x9237);
		assert(l1_dsp_camp_level(i) == L1_LEVEL_NONE);
		assert(*slot == 0x9237);
		*slot = 0xff80;
		assert(l1_dsp_camp_level(i) == 0);
		assert(*slot == 0xff80);
		*slot = 0xfffc;
		assert(l1_dsp_mon_level(i) == -4);
		assert(*slot == UINT16_MAX);
	}
}

/* Eight-bit RACH, gsm-l1-dsp.md fact 17. BSIC zero hid a swapped
 * selector and BSIC in the original access tests. */
static void check_rach(void) {
	for (unsigned int bsic = 0; bsic < 64; bsic++) {
		for (unsigned int ra = 0; ra < 256; ra++) {
			const uint16_t expected[] = {1, 0, 0, ra, bsic};

			memset(&ram[0xc8], 0xff, sizeof(expected));
			l1_dsp_rach_words(ra, bsic);
			assert(memcmp(&ram[0xc8], expected, sizeof(expected)) == 0);
		}
	}
}

/* The PTCCH's burst and the block of advances, the odd indices in the high bytes (EL71 A0B188F8,
 * A0B206EC, A0B20706). */
static void check_ptcch(void) {
	const uint16_t narrow[] = {1, 0, 0, 0x7F, 21}, wide[] = {2, 0, 0, 0x7FF, 21};
	uint8_t octet = 0;

	l1_dsp_ptcch_burst(21, false);
	assert(!memcmp(&ram[0xC8], narrow, sizeof(narrow)));
	l1_dsp_ptcch_burst(21, true);
	assert(!memcmp(&ram[0xC8], wide, sizeof(wide)));
	for (unsigned int i = 0; i < 8; i++)
		ram[0x24E + i] = (uint16_t)((2 * i + 1) << 8 | 2 * i);
	l1_dsp_ptcch_clear();
	assert(!l1_dsp_ptcch_octet(5, &octet));
	for (uint16_t status = 0; status < 4; status++) {
		ram[0x24D] = status;
		for (uint8_t i = 0; i < 16; i++)
			assert(l1_dsp_ptcch_octet(i, &octet) == (status < 2) && (status > 1 || octet == i));
	}
}

int main(void) {
	check_rach();
	check_ptcch();
	check_modulator_band();
	check_monitors();
	/* Assignment at TN7 polls frame 3193 before the next TBF on TN2. */
	assert(l1_pdch_wait_slot(3193, 3202));
	assert(l1_pdch_wait_slot(3201, 3202));
	assert(!l1_pdch_wait_slot(3202, 3202));
	assert(!l1_pdch_wait_slot(3203, 3202));
	assert(!l1_pdch_wait_slot(3193, UINT32_MAX));
	assert(l1_pdch_wait_slot(2715647, 0));
	assert(!l1_pdch_wait_slot(2715649, 0));
	static const unsigned int bytes[] = {23, 34, 40, 54};
	uint8_t tx[54], rx[54], len;
	bool good, data;
	struct gsm_l1_channel serving = {.band = GSM_L1_BAND_DCS1800, .arfcn = 517};
	struct gsm_l1_assignment assignment = {0};
	assert(l1_assigned_carrier(&assignment, serving, 0).arfcn == 517);
	assignment.fixed = true;
	assignment.carrier.band = GSM_L1_BAND_GSM900;
	assert(l1_assigned_carrier(&assignment, serving, 0).band == GSM_L1_BAND_GSM900);
	assert(l1_assigned_carrier(&assignment, serving, 0).arfcn == 0);
	assignment.carrier.arfcn = 30;
	assert(l1_assigned_carrier(&assignment, serving, 0).arfcn == 30);
	assignment.fixed = false;
	assert(l1_assigned_carrier(&assignment, serving, 0).arfcn == 517);
	assert(gsm_l1_gsm900_arfcn(124) && !gsm_l1_gsm900_arfcn(125));
	assert(!gsm_l1_gsm900_arfcn(974) && gsm_l1_gsm900_arfcn(975));
	assert(gsm_l1_gsm900_arfcn(1023) && !gsm_l1_gsm900_arfcn(1024));
	assert(gsm_l1_tch_type(0) == 1 && gsm_l1_tch_type(1) == 1);
	assert(gsm_l1_tch_type(0x21) == 2 && gsm_l1_tch_type(0x41) == 0);
	assert(gsm_l1_pdch_slot(0, 4) == GSM_L1_PDCH_NONE);
	assert(gsm_l1_pdch_slot(0x14, 4) == 4);
	assert(gsm_l1_pdch_slot(0x04, 4) == 2);
	assert(gsm_l1_pdch_slot(0x80, GSM_L1_PDCH_NONE) == 7);
	for (unsigned int i = 0; i < sizeof(tx); i++)
		tx[i] = (uint8_t)(i + 1);
	for (unsigned int n = 0; n <= 255; n++) {
		int expected = -1;
		for (int i = 0; i < 4; i++)
			if (n == bytes[i])
				expected = i;
		assert(gsm_l1_pdch_coding(n) == expected);
	}
	uint16_t count;
	for (unsigned int cs = 0; cs < 4; cs++) {
		memset(ram, 0xff, sizeof(ram));
		l1_dsp_pdch_ul(tx, bytes[cs], false);
		assert(!l1_dsp_pdch_ul_selected());
		ram[0x56a] = 0;
		l1_dsp_pdch_ul(tx, bytes[cs], false);
		assert(l1_dsp_pdch_ul_selected());
		assert(ram[UL] == cs && ram[UL + 1] == 0x0201);
		unsigned int words = (bytes[cs] + 1) / 2;
		assert(ram[UL + words + 1] == 0xffff);
		if (!cs)
			assert(ram[UL + words] == 23);
		memcpy(ram + DL + 3, ram + UL + 1, words * sizeof(uint16_t));
		ram[DL + 2] = cs;
		for (unsigned int status = 0; status < 4; status++) {
			ram[DL + 1] = status;
			ram[DL] = 0xfe00 | 0x12d;
			count = 0;
			memset(rx, 0, sizeof(rx));
			assert(l1_dsp_pdch_dl(rx, &len, &good, &data, &count));
			assert(count == (cs == 3 ? 60 : 0x12d));
			assert(len == bytes[cs] && data && !memcmp(tx, rx, len));
			assert(good == (status == 0 || (cs == 0 && status == 1) || (cs == 3 && status == 2)));
			assert(!l1_dsp_pdch_dl(rx, &len, &good, &data, &count));
		}
	}
	/* FACCH has a separate presence word. Both status words accept 0 and 1. */
	for (unsigned int facch = 0; facch < 2; facch++) {
		unsigned int word = facch ? 0x143 : 0x151;
		for (unsigned int value = 0; value <= 2; value++) {
			count = 99;
			ram[word - 1] = 300 + facch;
			ram[word] = value;
			ram[word + 1] = 0x3210;
			ram[0x141] = 0;
			if (facch) {
				rx[0] = 0xaa;
				assert(!l1_dsp_tch_dl(rx, true, &count));
				assert(ram[word] == 3 && !ram[0x141] && rx[0] == 0xaa);
				ram[word] = value; /* next DSP opportunity */
			}
			assert(count == 99);
			ram[0x141] = 1;
			rx[0] = 0xaa;
			int expected = value < 2 ? 1 : -EBADMSG;
			assert(l1_dsp_tch_dl(rx, facch, &count) == expected);
			assert(count == 300 + facch);
			assert(ram[0x141] == 1 && ram[word] == 3);
			if (value < 2)
				assert(rx[0] == 0x10 && rx[1] == 0x32);
			else
				assert(rx[0] == 0xaa);
			assert(!l1_dsp_tch_dl(rx, facch, &count));
		}
	}
	uint8_t errors;
	unsigned int status;
	errors = 42;
	ram[0xd9] = 456;
	ram[L1_W_DL_STATUS] = 0x46;
	assert(!l1_dsp_dl_block(rx, &status, &errors) && ram[L1_W_DL_STATUS] == 0x46);
	assert(errors == 42);
	ram[L1_W_DL_STATUS] = 0x42;
	memset(rx, 0xaa, sizeof(rx));
	assert(l1_dsp_dl_block(rx, &status, &errors) && status == 0x42);
	assert(ram[L1_W_DL_STATUS] == 0x43 && !l1_dsp_dl_block(rx, &status, &errors));
	for (unsigned int i = 0; i < GSM_L1_BLOCK_BYTES; i++)
		assert(rx[i] == 0);
	assert(errors == UINT8_MAX);
	ram[0xd9] = 12;
	ram[L1_W_DL_STATUS] = 0x40;
	ram[L1_W_DL_BLOCK] = 0x1234;
	assert(l1_dsp_dl_block(rx, &status, &errors) && status == 0x40 && rx[0] == 0x34 && rx[1] == 0x12);
	assert(errors == 12);
	l1_dsp_pdch_ul(tx, 23, true);
	assert(ram[UL] == 6 && l1_dsp_pdch_ul_selected());
	/* The acknowledgement in access bursts (EL71 A0B2002E, A0B20056): 8 bits, then 11. */
	l1.bsic = 0x2d;
	memset(ram, 0xaa, sizeof(ram));
	l1_dsp_pdch_ul((const uint8_t[]){0x7f}, 1, true);
	assert(!memcmp(ram + UL, (const uint16_t[]){4, 0, 0, 0x7f, 0x2d}, 10));
	assert(ram[UL + 0x52] == 0xffff && l1_dsp_pdch_ul_selected());
	l1_dsp_pdch_ul((const uint8_t[]){0xfc, 0x07}, 2, true);
	assert(!memcmp(ram + UL, (const uint16_t[]){5, 0, 0, 0x7fc, 0x2d}, 10));
	l1_dsp_pdch_ul(NULL, 0, false);
	assert(ram[UL] == 0xffff && !l1_dsp_pdch_ul_selected());
	return 0;
}
