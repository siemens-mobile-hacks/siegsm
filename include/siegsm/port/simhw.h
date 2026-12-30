/* SPDX-License-Identifier: MIT */
/*
 * The SIM interface as platform/sim drives it: the PMB887x USIM module's UART, its clock and
 * reset, and the SIM supply. The host firmware implements every function (doc/api.md, section
 * 4.5); they mirror a register-level driver one to one. Thread context unless noted.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The card's clock, FPI1 / 4 / RMC with RMC = 4: the stock's 3.25 MHz. */
#define SIMHW_CLOCK_HZ 3250000u
/* Clocks per ETU after a reset: 372 (BRF 93). */
#define SIMHW_ETU_DEFAULT 372u

/* The module's clock, events and interrupts (stock 1.2558 s): RMC 4, byte complete, parity error
 * and overrun as events, the ERR and OK interrupts unmasked (the first call attaches their
 * handler). Call before each activation. */
void simhw_init(void);
/* The card's activation, the stock's (doc/hw/sim.md facts 5-6): the interface, the supply, the
 * I/O line, the clock, the UART, 13.8 ms with reset low, then reset high: the card's ATR follows.
 * Error signalling is off until simhw_error_signal(true). Returns 0, or the PMIC's negative
 * errno when the supply could not be switched (the activation goes on regardless). */
int simhw_activate(void);
/* The receiver's convention: inverse (an ATR that starts with 0x03 read directly) or direct. */
void simhw_inverse(bool inverse);
/* Parity error signalling and repetition (ERROFF clear): off for the ATR and the PPS, on for T=0. */
void simhw_error_signal(bool on);
/* The stock's three rates after the ATR and the PPS (doc/hw/sim.md facts 23-24): clocks per ETU
 * (BRF = clocks / 4), extra ETU after each sent byte (TXSPC) and the receive-to-send spacing in
 * 1/16 ETU (RXSPC). */
enum simhw_rate {
	SIMHW_RATE_372 = 0, /* BRF 0x5D, TXSPC 3, RXSPC 0x28 */
	SIMHW_RATE_64 = 1,  /* BRF 0x10, TXSPC 2, RXSPC 0xFF */
	SIMHW_RATE_32 = 2,  /* BRF 0x08, TXSPC 2, RXSPC 0xFF */
};
/* Sets a rate as the stock does: BRF, then TXSPC, then RXSPC. The byte timings below follow. */
void simhw_rate(enum simhw_rate rate);
/* Clocks per ETU at a rate. */
unsigned int simhw_rate_clocks(enum simhw_rate rate);
/* The ETU in microseconds at the current setting. */
unsigned int simhw_etu_us(void);
/* One byte either way, waiting up to timeout_us for the line to finish it. -ETIMEDOUT when the
 * line stays silent, -EIO on an overrun. A received byte with a parity error is waited past (the
 * sender repeats it) and counted.
 * A sent byte and a received one raise the same OK: answered names the byte the card answers
 * (the last before the card's turn), whose OK the card's first byte may follow 12 ETU later. Its
 * OK is taken with IRQ masked at fast rates; when it was still taken too late to tell the two
 * apart, the send returns -EIO (the answer may be lost: the exchange is out of step). */
int simhw_send(uint8_t byte, uint32_t timeout_us, bool answered);
int simhw_receive(uint8_t *byte, uint32_t timeout_us);
/* Parity errors seen since the last activation. */
unsigned int simhw_parity_errors(void);
/* The line's counters since boot (parity: since the last activation), for diagnostics. */
struct simhw_counters {
	unsigned int parity;
	unsigned int line_overruns; /* the module's receiver overran (STAT OVRRUN) */
	unsigned int ring_overruns; /* the ring was full when a byte came */
	unsigned int pending;       /* received bytes not read yet */
	bool tx_busy;               /* a sent byte's OK has not come */
	unsigned int tx_late;       /* sent bytes whose OK was taken 24 ETU or more after the write */
	uint32_t tx_worst_us;       /* the longest write-to-OK time */
	uint32_t tx_hist[8];        /* the last 8 write-to-OK times, oldest first */
};
void simhw_counters(struct simhw_counters *out);
/* Tests: the card's first byte after each of the next n answered sends is dropped as an OK merged
 * with the send's was (RXB not read), so the exchange stalls as it did then. */
void simhw_lose_answers(unsigned int n);
/* SIM_STAT and SIM_RIS, for diagnostics. */
uint32_t simhw_stat(void);
uint32_t simhw_ris(void);

/* What the last activation saw (doc/hw/sim.md, "Diagnostics"). While the card is held in reset
 * its I/O line idles high on the pull-up to VDD_SIM, so anything received then means the line
 * was low: no supply, or a short. */
struct simhw_diag {
	uint16_t reset_bytes;  /* bytes received with reset low, dropped before reset high */
	uint16_t reset_errors; /* parity errors and overruns with reset low */
	uint16_t events;       /* the module's OK and ERR events taken since the activation */
	int16_t supply;        /* SUPPLY_ENABLE_1 read back after the supply write, or -errno */
	int16_t mode;          /* SUPPLY_MODE read back, or -errno */
	uint32_t con;          /* SIM_CON with reset high */
};
void simhw_diag(struct simhw_diag *out);
/* The card's clock stopped at a level, and the module with it, half a second after the last answer.
 * No other call but the start, an activation or the deactivation until it runs again; start returns
 * when the card takes a command (744 clocks, GSM 11.11 5.6). A host may do nothing in both. */
void simhw_clock_stop(bool high);
void simhw_clock_start(void);
/* The card's deactivation, the stock's (doc/hw/sim.md fact 8): reset low, the clock, the I/O
 * line and the supply off, the interface off. */
void simhw_off(void);
/* Leave the card off, inhibit later supply enables and verify the card rail off for restart.
 * Also called after an exchange or recovery already switched the card off. */
int simhw_prepare_reset(void);

#ifdef __cplusplus
}
#endif
