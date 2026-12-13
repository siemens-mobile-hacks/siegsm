/* SPDX-License-Identifier: MIT */
/*
 * The SIM interface: an ISO 7816 smart card on the SGOLD2 SIM module (doc/hw/gsm-l1-calibration.md
 * facts 10-13), in character mode, powered by the PMIC (doc/hw/sim.md). The module frames one
 * byte at a time: a write to TXB sends a byte, and every byte sent or received raises the UARTOK
 * status and the OK interrupt (facts 12, 15). The handler keeps each received byte in a ring until
 * it is read, so the reading thread may be held off for many bytes, at any CPU clock. The protocol
 * (ATR, PPS, T=0) is platform/sim's; this is the line.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The card's clock, FPI1 / 4 / RMC with RMC = 4: the stock's 3.25 MHz. */
#define HAL_SIM_CLOCK_HZ 3250000u
/* Clocks per ETU after a reset: 372 (BRF 93). */
#define HAL_SIM_ETU_DEFAULT 372u

/* The module's clock, events and interrupts (stock 1.2558 s): RMC 4, byte complete, parity error
 * and overrun as events, the ERR and OK interrupts unmasked (the first call attaches their
 * handler). Call before each activation. */
void hal_sim_init(void);
/* The card's activation, the stock's (doc/hw/sim.md facts 5-6): the interface, the supply, the
 * I/O line, the clock, the UART, 13.8 ms with reset low, then reset high: the card's ATR follows.
 * Error signalling is off until hal_sim_error_signal(true). Returns 0, or the PMIC's negative
 * errno when the supply could not be switched (the activation goes on regardless). */
int hal_sim_activate(void);
/* The receiver's convention: inverse (an ATR that starts with 0x03 read directly) or direct. */
void hal_sim_inverse(bool inverse);
/* Parity error signalling and repetition (ERROFF clear): off for the ATR and the PPS, on for T=0. */
void hal_sim_error_signal(bool on);
/* The stock's three rates after the ATR and the PPS (doc/hw/sim.md facts 23-24): clocks per ETU
 * (BRF = clocks / 4), extra ETU after each sent byte (TXSPC) and the receive-to-send spacing in
 * 1/16 ETU (RXSPC). */
enum hal_sim_rate {
	HAL_SIM_RATE_372 = 0, /* BRF 0x5D, TXSPC 3, RXSPC 0x28 */
	HAL_SIM_RATE_64 = 1,  /* BRF 0x10, TXSPC 2, RXSPC 0xFF */
	HAL_SIM_RATE_32 = 2,  /* BRF 0x08, TXSPC 2, RXSPC 0xFF */
};
/* Sets a rate as the stock does: BRF, then TXSPC, then RXSPC. The byte timings below follow. */
void hal_sim_rate(enum hal_sim_rate rate);
/* Clocks per ETU at a rate. */
unsigned int hal_sim_rate_clocks(enum hal_sim_rate rate);
/* The ETU in microseconds at the current setting. */
unsigned int hal_sim_etu_us(void);
/* One byte either way, waiting up to timeout_us for the line to finish it. -ETIMEDOUT when the
 * line stays silent, -EIO on an overrun. A received byte with a parity error is waited past (the
 * sender repeats it) and counted.
 * A sent byte and a received one raise the same OK: answered names the byte the card answers
 * (the last before the card's turn), whose OK the card's first byte may follow 12 ETU later. Its
 * OK is taken with IRQ masked at fast rates; when it was still taken too late to tell the two
 * apart, the send returns -EIO (the answer may be lost: the exchange is out of step). */
int hal_sim_send(uint8_t byte, uint32_t timeout_us, bool answered);
int hal_sim_receive(uint8_t *byte, uint32_t timeout_us);
/* Parity errors seen since the last activation. */
unsigned int hal_sim_parity_errors(void);
/* The line's counters since boot (parity: since the last activation), for diagnostics. */
struct hal_sim_counters {
	unsigned int parity;
	unsigned int line_overruns; /* the module's receiver overran (STAT OVRRUN) */
	unsigned int ring_overruns; /* the ring was full when a byte came */
	unsigned int pending;       /* received bytes not read yet */
	bool tx_busy;               /* a sent byte's OK has not come */
	unsigned int tx_late;       /* sent bytes whose OK was taken 24 ETU or more after the write */
	uint32_t tx_worst_us;       /* the longest write-to-OK time */
	uint32_t tx_hist[8];        /* the last 8 write-to-OK times, oldest first */
};
void hal_sim_counters(struct hal_sim_counters *out);
/* Tests: the card's first byte after each of the next n answered sends is dropped as an OK merged
 * with the send's was (RXB not read), so the exchange stalls as it did then. */
void hal_sim_lose_answers(unsigned int n);
/* SIM_STAT and SIM_RIS, for diagnostics. */
uint32_t hal_sim_stat(void);
uint32_t hal_sim_ris(void);

/* What the last activation saw (doc/hw/sim.md, "Diagnostics"). While the card is held in reset
 * its I/O line idles high on the pull-up to VDD_SIM, so anything received then means the line
 * was low: no supply, or a short. */
struct hal_sim_diag {
	uint16_t reset_bytes;  /* bytes received with reset low, dropped before reset high */
	uint16_t reset_errors; /* parity errors and overruns with reset low */
	uint16_t events;       /* the module's OK and ERR events taken since the activation */
	int16_t supply;        /* SUPPLY_ENABLE_1 read back after the supply write, or -errno */
	int16_t mode;          /* SUPPLY_MODE read back, or -errno */
	uint32_t con;          /* SIM_CON with reset high */
};
void hal_sim_diag(struct hal_sim_diag *out);
/* The card's deactivation, the stock's (doc/hw/sim.md fact 8): reset low, the clock, the I/O
 * line and the supply off, the interface off. */
void hal_sim_off(void);
/* As above, also inhibit later supply enables and verify the card rail off for restart. */
int hal_sim_prepare_reset(void);
