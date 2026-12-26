/* SPDX-License-Identifier: MIT */
/*
 * The SIM card on the SIM line (siegsm/port/simhw.h) (doc/hw/gsm-l1-calibration.md, "SIM"; doc/hw/sim.md): the
 * activation with the ATR, the PPS to the card's clock rate, and T=0 command APDUs in software:
 * the procedure byte, the null bytes the card sends while it works, the status words. The stock
 * leaves T=0 to the module's hardware mode (fact 12); in software the line's byte-complete event
 * is the only timing the protocol needs, so nothing depends on the card's speed.
 *
 * Threads: one exchange at a time, under a lock; every function blocks for the card. Errors are
 * negative errno values: -ETIMEDOUT (no card answers, or the card stopped answering), -EIO (the
 * line: an overrun, a PPS the card did not echo), -ENOTSUP (an ATR whose first byte is no
 * convention), -EINVAL (an APDU without a header, or with more data than its P3 says).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SIM_ATR_MAX 33u
#define SIM_APDU_MAX 261u /* header, 255 data bytes and Le */
/* The stock's activations per start, 92 ms apart (doc/hw/sim.md fact 9). */
#define SIM_ATTEMPTS 3u

struct sim_atr {
	uint8_t bytes[SIM_ATR_MAX];
	uint8_t len;
	uint8_t fi; /* the clock rate index of TA1 (Fi), 0 when the ATR has no TA1 */
	uint8_t di; /* the bit rate adjustment index of TA1 (Di) */
	uint8_t ta1;
	bool has_ta1;
};

enum sim_state {
	SIM_OFF = 0,     /* never started, or stopped */
	SIM_UP,          /* the ATR came (and the PPS, when the card asked for one) */
	SIM_NO_ATR,      /* nothing on the line after the reset: no card, or no supply */
	SIM_ATR_CUT,     /* the ATR stopped part-way */
	SIM_BAD_ATR,     /* the first byte is neither convention */
	SIM_PARITY,      /* only bytes with parity errors came */
	SIM_LINE_ERROR,  /* an overrun */
	SIM_PPS_FAILED,  /* the card did not echo the PPS */
};

/* What the last start found, for the log and the console. */
struct sim_status {
	uint8_t state;                /* enum sim_state */
	int err;                      /* the last start's result, 0 or a negative errno */
	uint8_t attempts;             /* activations in the last start */
	uint8_t bytes[SIM_ATR_MAX];   /* the ATR, or what came before the failure */
	uint8_t len;
	bool inverse;                 /* the card uses the inverse convention */
	bool pps;                     /* a PPS was exchanged */
	uint16_t etu;                 /* clocks per ETU now */
	uint8_t classes;              /* the ATR's class indicator: bit 0 A (5 V), 1 B (3 V), 2 C (1.8 V); 0 not given */
	uint16_t parity;              /* parity errors in the last attempt */
	uint32_t stat;                /* SIM_STAT after the last attempt */
	uint32_t ris;                 /* SIM_RIS after the last attempt */
	int supply;                   /* the PMIC's answer to the supply, 0 or a negative errno */
	uint32_t first_byte_us;       /* reset high to the ATR's first byte; 0 when none came */
	/* The last attempt's line, printed after a failure (doc/hw/sim.md, "Diagnostics"). */
	uint16_t reset_bytes;         /* bytes received while the card was held in reset */
	uint16_t reset_errors;        /* parity errors and overruns then */
	uint16_t events;              /* the SIM module's OK and ERR events in the attempt */
	int16_t supply_reg;           /* SUPPLY_ENABLE_1 read back after the supply write, or -errno */
	int16_t mode_reg;             /* SUPPLY_MODE read back, or -errno */
	uint32_t con;                 /* SIM_CON with reset high */
	uint32_t starts;              /* sim_start() calls since boot */
	uint32_t recoveries;          /* failed exchanges that a reset and a repeat brought back */
};

/* The card: up to SIM_ATTEMPTS activations, each with the ATR (returned) and the PPS when the
 * card's TA1 names a rate the line can run. A "sim:" line goes to the log whenever the result
 * differs from the last one. A card already up is left as it is: 0 and its ATR's bytes. */
int sim_start(struct sim_atr *atr);
/* One command APDU: CLA INS P1 P2 P3 [P3 data bytes] [Le]. Case 1 (P3 0, no data) gets the
 * status; case 3 (data, no Le) sends the data and gets the status; case 2 (P3 is Le, no data)
 * gets Le bytes and the status; case 4 (data then Le) sends the data and gets the status, 61 xx
 * for the caller's GET RESPONSE, as with OsmocomBB's firmware. The answer (data, SW1, SW2) goes
 * to resp: its length, or a negative errno. A SIM Toolkit command (10, 12, 14, C2) first waits, up
 * to 0.5 s, for the GET RESPONSE after a 9F xx to another command; -EBUSY after 2 s of such waits. */
int sim_apdu(const uint8_t *apdu, size_t len, uint8_t *resp, size_t max);
/* An ENVELOPE that is answered 9E xx or 9F xx is followed by its GET RESPONSE at once, before any
 * other command: the data come before the ENVELOPE's own status word. */

/* The length of the command that the card wants fetched (GSM 11.14 6.2): 91 xx after any command, 0
 * after 90 00 or a FETCH. sim_take_proactive() clears it. */
uint8_t sim_proactive(void);
uint8_t sim_take_proactive(void);
/* How often a card has been started, recoveries included: after each it needs its profile again. */
unsigned sim_activations(void);
/* An exchange that fails on the line (-ETIMEDOUT, -EIO) leaves the card out of step: sim_apdu()
 * resets it, verifies CHV1 again with the PIN this card last accepted, selects again the DF path
 * and EF the successful SELECTs left, repeats the command before a GET RESPONSE, and sends the command
 * again, up to twice, with a "sim: reset after" line each time. PIN commands and INCREASE are not
 * repeated. Only when that fails too does the error reach the caller.
 * The PIN goes to the card again only with all three tries left, and is forgotten when the card was
 * gone and at the first PIN command that was refused or not answered. */
/* Stops the card's clock half a second after the last exchange, if the card allows it (GSM 11.11 9.2.1,
 * the file characteristics) and isn't waiting for its PIN; the next exchange starts it again. Call it
 * now and then: it returns the milliseconds until it is of use again, or -1: after the next exchange. */
int sim_clock_poll(void);
/* True once after a reset that left the card without an accepted PIN: the user has to type it. */
bool sim_take_pin_lost(void);
/* Tests: the card's first answer byte after each of the next n commands' last
 * byte is lost on the line (simhw_lose_answers()). */
void sim_test_lose_answers(unsigned int n);
/* The card off until the next sim_start(). */
void sim_stop(void);
/* Restart only. Reject further activations and exchanges until reset. Returns 1 if
 * deactivated, 0 if already inactive, or a negative error if reset is unsafe. */
int sim_prepare_reset(uint32_t timeout_ms);
/* The card is up (sim_start() succeeded and nothing stopped it since). */
bool sim_up(void);
void sim_status(struct sim_status *out);
/* One line for the log and the console: "up ATR 3B ... (...)", "no ATR after 3 attempts ...". */
void sim_describe(const struct sim_status *s, char *buf, size_t len);
