/* SPDX-License-Identifier: MIT */
/*
 * hal/sim and platform/sim: the emulator's virtual SIM card (its model: ATR 3B 10 95, TA1 asking
 * for 512 / 16 clocks per ETU) answers the reset, the PPS and T=0 commands: SELECT MF, STATUS
 * with its data, the way into DF_GSM and EF IMSI with READ BINARY, RUN GSM ALGORITHM as a case
 * 4 with its 9F 0C and GET RESPONSE, error statuses (67 10 after a wrong length, 94 04 for a
 * file that isn't), a case 1 answer, and an APDU the protocol rejects. On a
 * board without a card sim_start() fails with a timeout and nothing else runs.
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <hal/os.h>
#include <hal/sim.h>
#include <platform/sim.h>
#include <pmb887x.h>

#include "tap.h"

static uint8_t resp[SIM_APDU_MAX];
static int last;

static int apdu(const uint8_t *a, size_t n) {
	last = sim_apdu(a, n, resp, sizeof(resp));
	tap_diag("%02x %02x %02x %02x %02x: ret %d", a[0], a[1], a[2], a[3], a[4], last);
	for (int i = 0; i < (last > 0 ? last : 0); i++)
		tap_diag(" %02x", resp[i]);
	return last;
}

HALTEST_SUITE(sim) {
	static const uint8_t select_mf[] = {0xA0, 0xA4, 0x00, 0x00, 0x02, 0x3F, 0x00};
	static const uint8_t status[] = {0xA0, 0xF2, 0x00, 0x00, 0x17};
	static const uint8_t select_df_gsm[] = {0xA0, 0xA4, 0x00, 0x00, 0x02, 0x7F, 0x20};
	static const uint8_t select_imsi[] = {0xA0, 0xA4, 0x00, 0x00, 0x02, 0x6F, 0x07};
	static const uint8_t read_imsi[] = {0xA0, 0xB0, 0x00, 0x00, 0x09};
	static const uint8_t run_gsm[] = {0xA0, 0x88, 0x00, 0x00, 0x10,
	                                  0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
	                                  0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x0C};
	static const uint8_t get_response[] = {0xA0, 0xC0, 0x00, 0x00, 0x0C};
	static const uint8_t bad_run_gsm[] = {0xA0, 0x88, 0x00, 0x00, 0x01, 0x00};
	static const uint8_t invalidate[] = {0xA0, 0x04, 0x00, 0x00, 0x00};
	static const uint8_t bad_file[] = {0xA0, 0xA4, 0x00, 0x00, 0x02, 0x6F, 0xFE};
	struct sim_atr atr;
	int r;

	r = sim_start(&atr);
	tap_diag("sim_start %d, ATR len %u, Fi %u Di %u", r, atr.len, atr.fi, atr.di);
	for (unsigned int i = 0; i < atr.len; i++)
		tap_diag(" ATR %02x", atr.bytes[i]);
	if (!tap_ok(r == 0, "sim_start: the card answers the reset"))
		return;
	tap_eq_u32("after the PPS: BRF 8, the stock's (doc/hw/sim.md fact 23)", 8,
	           SIM_BRF & SIM_BRF_BRF);
	tap_eq_u32("after the PPS: TXSPC 2, the stock's (fact 23)", 2, SIM_TXSPC & SIM_TXSPC_TXSPC);
	tap_eq_u32("after the PPS: RXSPC 0xFF, the stock's (fact 23)", 0xFF,
	           SIM_RXSPC & SIM_RXSPC_RXSPC);
	struct hal_sim_diag d;

	hal_sim_diag(&d);
	tap_diag("diag: in reset %u bytes %u errors, events %u, CON 0x%lx, 06 %d 0a %d",
	         d.reset_bytes, d.reset_errors, d.events, (unsigned long)d.con, d.supply, d.mode);
	tap_eq_u32("diag: nothing on the line with reset low", 0, d.reset_bytes + d.reset_errors);
	tap_ok(d.supply >= 0 && (d.supply & 0x10) != 0, "diag: SUPPLY_ENABLE_1 bit 4 (VDD_SIM) reads back on");
	tap_ok(d.mode >= 0 && (d.mode & 0x02) != 0, "diag: SUPPLY_MODE bit 1 (2.9 V) reads back on");
	tap_ok(d.events > 0, "diag: the ATR's bytes counted as events (%u)", d.events);
	tap_eq_u32("diag: CON with reset high, the stock's 0x246C", 0x246C, d.con);
	tap_eq_u32("ATR: three bytes, TS 3B", 0x3B, atr.bytes[0]);
	tap_eq_u32("ATR length", 3, atr.len);
	tap_eq_u32("ATR: TA1 95 (Fi 512, Di 16)", 0x95, atr.bytes[2]);
	tap_eq_u32("Fi index 9", 9, atr.fi);
	tap_eq_u32("Di index 5", 5, atr.di);
	tap_in_range("ETU after the PPS: 32 clocks, about 10 us", hal_sim_etu_us(), 9, 10);

	r = apdu(select_mf, sizeof(select_mf));
	tap_ok(r == 2 && resp[0] == 0x9F, "SELECT MF: 9F xx");
	r = apdu(status, sizeof(status));
	tap_ok(r == 25 && resp[23] == 0x90 && resp[24] == 0x00, "STATUS: 23 bytes and 90 00 (ret %d)", r);
	/* The answer arrives while nothing reads (interrupts on, 10 ms, about 70 byte times): every
	   byte is kept. A real card would overrun a polled line here; the emulator's card waits for
	   RXB to be read (doc/emu-gaps/2026-12-11-sim-card-waits-for-rxb.md). */
	for (unsigned int i = 0; i < sizeof(status); i++)
		hal_sim_send(status[i], 10000, i == sizeof(status) - 1);
	hal_udelay(10000);
	uint8_t b = 0;
	unsigned int got = 0;
	r = 0;
	while (r == 0 && got < 26 && (r = hal_sim_receive(&b, 20000)) == 0)
		resp[got++] = b;
	tap_ok(got == 26 && resp[0] == 0xF2 && resp[24] == 0x90 && resp[25] == 0x00,
	        "STATUS read after a 10 ms hold-off: F2, 23 bytes, 90 00 (%u bytes, ret %d)", got, r);
	/* IRQ held off past the answered byte (a NOR write-buffer program does that): the card's
	   procedure byte comes 12 ETU after that byte's OK, and must not be taken for the same OK. */
	for (unsigned int i = 0; i < 4; i++)
		hal_sim_send(select_mf[i], 10000, false);
	hal_irqstate_t held = hal_irq_save();
	int sent = hal_sim_send(select_mf[4], 10000, true);
	hal_udelay(1000);
	hal_irq_restore(held);
	b = 0;
	r = hal_sim_receive(&b, 20000);
	tap_ok(sent == 0 && r == 0 && b == 0xA4,
	       "SELECT MF with IRQ held 1 ms after the header: procedure byte A4 (send %d, ret %d, 0x%02x)",
	       sent, r, b);
	got = 0;
	r = hal_sim_send(select_mf[5], 10000, false);
	if (r == 0)
		r = hal_sim_send(select_mf[6], 10000, true);
	while (r == 0 && got < 2 && (r = hal_sim_receive(&b, 20000)) == 0)
		resp[got++] = b;
	tap_ok(got == 2 && resp[0] == 0x9F, "and its status 9F xx (%u bytes, ret %d)", got, r);
	r = apdu(select_df_gsm, sizeof(select_df_gsm));
	tap_ok(r == 2 && resp[0] == 0x9F, "SELECT DF_GSM: 9F xx");
	r = apdu(select_imsi, sizeof(select_imsi));
	tap_ok(r == 2 && resp[0] == 0x9F, "SELECT EF IMSI: 9F xx");
	r = apdu(read_imsi, sizeof(read_imsi));
	tap_ok(r == 11 && resp[8] != 0xFF && resp[9] == 0x90 && resp[10] == 0x00, "READ BINARY EF IMSI: 9 bytes and 90 00");
	uint8_t imsi[11];
	for (unsigned int i = 0; i < sizeof(imsi); i++)
		imsi[i] = resp[i];
	r = apdu(run_gsm, sizeof(run_gsm));
	tap_ok(r == 2 && resp[0] == 0x9F && resp[1] == 0x0C, "RUN GSM ALGORITHM: 9F 0C (12 bytes offered)");
	r = apdu(get_response, sizeof(get_response));
	tap_ok(r == 14 && resp[12] == 0x90 && resp[13] == 0x00, "GET RESPONSE: SRES, Kc and 90 00");
	r = apdu(bad_run_gsm, sizeof(bad_run_gsm));
	tap_ok(r == 2 && resp[0] == 0x67 && resp[1] == 0x10, "RUN GSM ALGORITHM with one data byte instead of 16: 67 10");
	r = apdu(invalidate, sizeof(invalidate));
	tap_ok(r == 2 && resp[0] == 0x98, "INVALIDATE (case 1): a status and nothing else (98 04)");
	r = apdu(bad_file, sizeof(bad_file));
	tap_ok(r == 2 && resp[0] == 0x94 && resp[1] == 0x04, "SELECT of a file that isn't: 94 04 (GS 11.11)");
	r = apdu(select_mf, 4);
	tap_eq_u32("an APDU without a header: -EINVAL", (uint32_t)-EINVAL, (uint32_t)r);
	r = apdu(run_gsm, sizeof(run_gsm) - 1);
	tap_ok(r == 2 && resp[0] == 0x9F && resp[1] == 0x0C, "RUN GSM ALGORITHM without Le (case 3): 9F 0C too");

	/* A lost answer byte (the stall of doc/hw/sim.md fact 21): the card is reset, DF_GSM and
	   EF IMSI selected again and the command repeated. */
	struct sim_status st;
	sim_status(&st);
	uint32_t recoveries = st.recoveries;
	/* The reset values, so that the checks after the recovery see the reset's own writes. */
	SIM_TXSPC = 0;
	SIM_RXSPC = 0x28;
	hal_sim_lose_answers(1);
	r = apdu(read_imsi, sizeof(read_imsi));
	sim_status(&st);
	bool same = r == 11;
	for (unsigned int i = 0; same && i < sizeof(imsi); i++)
		same = resp[i] == imsi[i];
	tap_ok(same && st.recoveries == recoveries + 1,
	        "READ BINARY with its answer lost: the card reset, EF IMSI again (ret %d, recoveries %lu)",
	        r, (unsigned long)(st.recoveries - recoveries));
	tap_eq_u32("after the reset's PPS: TXSPC 2 again", 2, SIM_TXSPC & SIM_TXSPC_TXSPC);
	tap_eq_u32("after the reset's PPS: RXSPC 0xFF again", 0xFF, SIM_RXSPC & SIM_RXSPC_RXSPC);
	r = apdu(run_gsm, sizeof(run_gsm));
	hal_sim_lose_answers(1);
	r = apdu(get_response, sizeof(get_response));
	tap_ok(r == 14 && resp[12] == 0x90 && resp[13] == 0x00,
	        "GET RESPONSE with its answer lost: RUN GSM ALGORITHM repeated, SRES and Kc (ret %d)", r);
	hal_sim_lose_answers(100);
	r = apdu(read_imsi, sizeof(read_imsi));
	hal_sim_lose_answers(0);
	tap_ok(r == -ETIMEDOUT, "every answer lost: the error after two resets (ret %d)", r);

	sim_stop();
	r = apdu(select_mf, sizeof(select_mf));
	tap_eq_u32("after sim_stop: -ENOTCONN", (uint32_t)-ENOTCONN, (uint32_t)r);
	r = sim_start(&atr);
	tap_ok(r == 0 && atr.len == 3, "sim_start again");
	r = apdu(select_mf, sizeof(select_mf));
	tap_ok(r == 2 && resp[0] == 0x9F, "and the card answers again");
	tap_ok(sim_prepare_reset(100) == 1 && !sim_up(), "restart releases an active card");
	tap_ok(sim_start(&atr) == -ECANCELED, "restart prevents reactivation");
	tap_ok(apdu(select_mf, sizeof(select_mf)) == -ENOTCONN, "no APDU after restart");
	tap_ok(sim_prepare_reset(100) == 0, "restart leaves an inactive card alone");
}
