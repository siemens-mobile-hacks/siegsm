/* SPDX-License-Identifier: MIT */
/*
 * The SIM card's protocol in software on the byte-synchronous SIM line (siegsm/port/simhw.h; API siegsm/sim.h). The
 * sequences are the stock's (doc/hw/gsm-l1-calibration.md facts 11-14, doc/hw/sim.md): the
 * activation, the ATR, the stock's PPS for the card's TA1 and its rate (BRF, TXSPC, RXSPC; pps.c);
 * without an ATR the card is deactivated and tried again 92 ms later, three times in all. T=0
 * follows ISO 7816-3 section 10: after the five header bytes the card answers with the procedure
 * byte, INS for all the remaining data, ~INS for one byte, anything else for the status.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <siegsm/port/l1hw.h>
#include <siegsm/port/log.h>
#include <siegsm/port/os.h>
#include <siegsm/port/simhw.h>

#include <siegsm/sim.h>

#include "pps.h"
#include "record.h"

/* Timeouts: the ATR's first byte comes within 40 000 clocks of the reset (12.3 ms at 3.25 MHz;
 * the stock waits 13.8 ms); its other bytes within 9600 ETU of each other (ISO 7816-3 8.2); the
 * card's first byte after a command or data within the work waiting time, for which the
 * standard's maximum is about 2 s at the default rate; a byte in a block within a few ETU,
 * generously. Null bytes (0x60) extend the wait, bounded by WORK_MAX_US. */
#define ATR_FIRST_US  30000u
#define ATR_GAP_ETU   9600u
#define PPS_US        10000u
#define ANSWER_US     2000000u
#define BYTE_US       20000u
#define WORK_MAX_US   10000000u
/* The whole exchange, whatever the card asks for: a full wait before and after the data, and
 * the data. A card may repeat its procedure byte once there is nothing left to transfer. */
#define EXCHANGE_MAX_US 30000000u
#define IDLE_ACKS_MAX   4u
/* How long a response the stack has yet to fetch keeps the SIM menu's commands back, and the
 * longest one of them waits. */
#define RESPONSE_MAX_MS 500u
#define MENU_WAIT_MS    2000u
#define MENU_POLL_MS    5u
/* doc/hw/sim.md fact 9: 20 ticks of 4.615 ms between attempts. */
#define RETRY_MS      92u
/* doc/hw/stock-sim.md fact 3.3. */
#define CLOCK_IDLE_MS 500u

static siegsm_mutex_t lock;
static bool lock_ready, up;
/* What the card last said of its clock and PIN: the file characteristics and the CHV1 status of a
 * directory (GSM 11.11 9.2.1); 0: nothing yet. */
static uint8_t characteristics, chv1_status;
static volatile bool clock_stopped;
static volatile uint32_t idle_since_ms;
/* A successful PPS can still overrun during a long T=0 response. Keep the
 * fast negotiation budget across recovery resets until the next start. */
static uint8_t pps_tries;
static volatile bool resetting;
static unsigned int etu_us;
static struct sim_status status;
static volatile uint8_t proactive;
static volatile unsigned int activations;
static uint8_t logged_state = SIM_OFF;
static int logged_err;

/* The restart task can race the first activation, including lock initialization. */
static void lock_prepare(bool reset) {
	siegsm_irqstate_t state = siegsm_irq_save();
	if (!lock_ready) {
		siegsm_mutex_init(&lock);
		lock_ready = true;
	}
	if (reset)
		resetting = true;
	siegsm_irq_restore(state);
}

static void lock_take(void) {
	lock_prepare(false);
	siegsm_mutex_lock(&lock);
}

/* An exchange with the card runs at 104 MHz or more, whatever the cap (FW89's D70). */
static void exchange(bool on) {
	if (on && clock_stopped) {
		simhw_clock_start();
		clock_stopped = false;
	}
	idle_since_ms = (uint32_t)(siegsm_time_us() / 1000u);
	l1hw_cpu_request(L1HW_CPU_SIM, on ? L1HW_CPU_104M : L1HW_CPU_LOW);
}

/* ---- the ATR ---- */

static int atr_byte(struct sim_atr *atr, uint8_t *b, uint32_t timeout_us) {
	int ret = simhw_receive(b, timeout_us);

	if (ret == 0 && atr->len < SIM_ATR_MAX)
		atr->bytes[atr->len++] = *b;
	return ret;
}

/* The ATR into atr; status gets the convention, the first byte's delay and the class indicator. */
static int atr_read(struct sim_atr *atr) {
	uint32_t gap_us = ATR_GAP_ETU * simhw_etu_us();
	bool tck = false, first = true;
	uint8_t y, k, ts, t0, t = 0;
	uint64_t reset = siegsm_time_us();
	int ret;

	ret = atr_byte(atr, &ts, ATR_FIRST_US);
	if (ret != 0)
		return ret;
	status.first_byte_us = (uint32_t)(siegsm_time_us() - reset);
	if (ts == 0x03u) {
		/* An inverse-convention card's 3F as the direct receiver sees it. */
		simhw_inverse(true);
		status.inverse = true;
		atr->bytes[0] = 0x3Fu;
	} else if (ts != 0x3Bu) {
		return -ENOTSUP;
	}
	ret = atr_byte(atr, &t0, gap_us);
	if (ret != 0)
		return ret;
	y = t0 >> 4;
	k = t0 & 0x0Fu;
	while (y != 0 && atr->len + 4u <= SIM_ATR_MAX) {
		uint8_t ta = 0, tb = 0, tc = 0, td = 0;

		if ((y & 1u) != 0 && (ret = atr_byte(atr, &ta, gap_us)) != 0)
			return ret;
		if ((y & 2u) != 0 && (ret = atr_byte(atr, &tb, gap_us)) != 0)
			return ret;
		if ((y & 4u) != 0 && (ret = atr_byte(atr, &tc, gap_us)) != 0)
			return ret;
		/* The first TA after T = 15 is the class indicator (ISO 7816-3 8.3). */
		if (!first && t == 15u && (y & 1u) != 0 && status.classes == 0)
			status.classes = ta & 0x3Fu;
		/* The first group's TA1 is the clock rate and bit rate the card wants. */
		if (first && (y & 1u) != 0) {
			atr->fi = ta >> 4;
			atr->di = ta & 0x0Fu;
			atr->ta1 = ta;
			atr->has_ta1 = true;
		}
		first = false;
		if ((y & 8u) != 0) {
			if ((ret = atr_byte(atr, &td, gap_us)) != 0)
				return ret;
			t = td & 0x0Fu;
			tck = tck || t != 0;
			y = td >> 4;
		} else {
			y = 0;
		}
	}
	for (uint8_t i = 0; i < k; i++) {
		uint8_t h;

		if ((ret = atr_byte(atr, &h, gap_us)) != 0)
			return ret;
	}
	if (tck) {
		uint8_t c;

		if ((ret = atr_byte(atr, &c, gap_us)) != 0)
			return ret;
	}
	return 0;
}

/* Sends p and reads the card's answer: the rate it agrees to, or a negative errno (-EIO for an
 * answer the stock refuses). */
static int pps(const struct sim_pps *p) {
	uint8_t echo[4];
	unsigned int len = 2;
	int ret;

	for (unsigned int i = 0; i < p->len; i++) {
		ret = simhw_send(p->req[i], PPS_US, i + 1u == p->len);
		if (ret != 0)
			return ret;
	}
	for (unsigned int i = 0; i < len; i++) {
		ret = simhw_receive(&echo[i], PPS_US);
		if (ret != 0)
			return ret;
		if (i == 1u && (len = sim_pps_echo_len(echo)) == 0)
			return -EIO;
	}
	ret = sim_pps_rate(p, echo, len);
	return ret < 0 ? -EIO : ret;
}

static void append(char *buf, size_t len, size_t *at, const char *fmt, ...) {
	va_list ap;
	int n;

	if (*at >= len)
		return;
	va_start(ap, fmt);
	n = vsnprintf(buf + *at, len - *at, fmt, ap);
	va_end(ap);
	if (n > 0)
		*at = *at + (size_t)n < len ? *at + (size_t)n : len - 1;
}

static const char *const STATE_NAMES[] = {"off", "up", "no ATR", "ATR cut short", "bad ATR",
                                          "parity errors only", "line overrun", "PPS not echoed"};

void sim_describe(const struct sim_status *s, char *buf, size_t len) {
	size_t at = 0;

	if (len == 0)
		return;
	buf[0] = '\0';
	append(buf, len, &at, "%s", s->state < sizeof(STATE_NAMES) / sizeof(STATE_NAMES[0]) ?
	                                    STATE_NAMES[s->state] : "?");
	if (s->state == SIM_OFF)
		return;
	if (s->state != SIM_UP)
		append(buf, len, &at, " (%d) after %u attempt%s", s->err, s->attempts,
		       s->attempts == 1 ? "" : "s");
	if (s->len > 0) {
		append(buf, len, &at, s->state == SIM_UP ? ", ATR" : ", bytes");
		for (unsigned int i = 0; i < s->len; i++)
			append(buf, len, &at, " %02x", s->bytes[i]);
		append(buf, len, &at, ", first byte %u us", (unsigned int)s->first_byte_us);
	}
	if (s->state == SIM_UP) {
		append(buf, len, &at, ", %s, %u clocks/ETU%s", s->inverse ? "inverse" : "direct",
		       s->etu, s->pps ? " (PPS)" : "");
		if (s->classes != 0)
			append(buf, len, &at, ", class%s%s%s", (s->classes & 1u) ? " A 5V" : "",
			       (s->classes & 2u) ? " B 3V" : "", (s->classes & 4u) ? " C 1.8V" : "");
		else
			append(buf, len, &at, ", no class indicator");
	}
	append(buf, len, &at, ", STAT 0x%x RIS 0x%x, parity %u", (unsigned int)s->stat,
	       (unsigned int)s->ris, s->parity);
	if (s->supply != 0)
		append(buf, len, &at, ", supply %d", s->supply);
	if (s->state > SIM_UP) {
		append(buf, len, &at, ", in reset %u bytes %u errors, events %u, CON 0x%x, PMIC",
		       s->reset_bytes, s->reset_errors, s->events, (unsigned int)s->con);
		if (s->supply_reg >= 0)
			append(buf, len, &at, " 06=%02x", s->supply_reg);
		else
			append(buf, len, &at, " 06 %d", s->supply_reg);
		if (s->mode_reg >= 0)
			append(buf, len, &at, " 0a=%02x", s->mode_reg);
		else
			append(buf, len, &at, " 0a %d", s->mode_reg);
	}
}

static void log_change(void) {
	char line[256];

	if (status.state == logged_state && status.err == logged_err)
		return;
	logged_state = status.state;
	logged_err = status.err;
	sim_describe(&status, line, sizeof(line));
	siegsm_log(status.state <= SIM_UP ? SIEGSM_LOG_INFO : SIEGSM_LOG_WARN, "sim: %s", line);
}

static uint8_t failure(int ret, const struct sim_atr *atr) {
	if (ret == -ENOTSUP)
		return SIM_BAD_ATR;
	if (ret == -EIO)
		return SIM_LINE_ERROR;
	if (atr->len > 0)
		return SIM_ATR_CUT;
	return simhw_parity_errors() > 0 ? SIM_PARITY : SIM_NO_ATR;
}

/* One activation: the ATR, the stock's PPS for its TA1 (tries: the start's PPS counter), then
 * the rate. extra: this activation is not counted against SIM_ATTEMPTS. */
static int attempt(struct sim_atr *atr, uint8_t *tries, bool *extra) {
	int ret;

	/* No memset in the bare builds: clear the ATR by hand. */
	for (unsigned int i = 0; i < SIM_ATR_MAX; i++)
		atr->bytes[i] = 0;
	atr->len = atr->fi = atr->di = atr->ta1 = 0;
	atr->has_ta1 = false;
	status.inverse = status.pps = false;
	status.classes = 0;
	status.first_byte_us = 0;
	status.etu = SIMHW_ETU_DEFAULT;
	sim_record_parity(simhw_parity_errors());
	status.supply = simhw_activate();
	etu_us = simhw_etu_us();
	ret = atr_read(atr);
	status.state = ret == 0 ? SIM_UP : failure(ret, atr);
	if (ret == 0) {
		struct sim_pps p;
		int rate = SIMHW_RATE_372;

		sim_pps_plan(atr->has_ta1, atr->ta1, tries, &p);
		*extra = p.extra_attempt;
		if (p.len > 0) {
			rate = pps(&p);
			status.pps = rate >= 0;
		}
		if (rate < 0) {
			/* The card is reset and tried again; the counter picks the next PPS. */
			ret = rate;
			status.state = SIM_PPS_FAILED;
		} else {
			simhw_rate((enum simhw_rate)rate);
			etu_us = simhw_etu_us();
			status.etu = (uint16_t)simhw_rate_clocks((enum simhw_rate)rate);
		}
	}
	status.len = atr->len;
	for (unsigned int i = 0; i < atr->len; i++)
		status.bytes[i] = atr->bytes[i];
	status.parity = (uint16_t)simhw_parity_errors();
	status.stat = simhw_stat();
	status.ris = simhw_ris();
	struct simhw_diag d;

	simhw_diag(&d);
	status.reset_bytes = d.reset_bytes;
	status.reset_errors = d.reset_errors;
	status.events = d.events;
	status.supply_reg = d.supply;
	status.mode_reg = d.mode;
	status.con = d.con;
	if (ret == 0)
		simhw_error_signal(true);
	sim_record_attempt(ret == 0);
	return ret;
}

/* Under the lock, at the exchange's clock: up to SIM_ATTEMPTS activations, one more when the
 * stock's PPS counter grants it (doc/hw/sim.md fact 24). */
static int power_up(struct sim_atr *atr) {
	unsigned int attempts = SIM_ATTEMPTS;
	int ret = -ETIMEDOUT;

	for (unsigned int i = 0; i < attempts; i++) {
		bool extra = false;

		if (i > 0) {
			simhw_off();
			siegsm_msleep(RETRY_MS);
		}
		/* No attempt has begun or the retry already deactivated the card. */
		if (resetting) {
			up = false;
			status.err = -ECANCELED;
			return -ECANCELED;
		}
		if (i == 0)
			simhw_init();
		status.attempts = (uint8_t)(i + 1u);
		ret = attempt(atr, &pps_tries, &extra);
		if (ret == 0)
			break;
		if (extra)
			attempts++;
	}
	if (ret != 0)
		simhw_off();
	status.err = ret;
	up = ret == 0;
	proactive = 0;
	characteristics = 0;
	if (up)
		activations++;
	sim_record_start(&status);
	log_change();
	return ret;
}

uint8_t sim_proactive(void) {
	return proactive;
}

uint8_t sim_take_proactive(void) {
	siegsm_irqstate_t state = siegsm_irq_save();
	uint8_t length = proactive;

	proactive = 0;
	siegsm_irq_restore(state);
	return length;
}

unsigned sim_activations(void) {
	return activations;
}

static int restore(const uint8_t *apdu);
static void chv1_forget(void);

int sim_start(struct sim_atr *atr) {
	int ret;

	lock_take();
	if (resetting) {
		siegsm_mutex_unlock(&lock);
		return -ECANCELED;
	}
	if (up) {
		for (unsigned int i = 0; i < status.len; i++)
			atr->bytes[i] = status.bytes[i];
		atr->len = status.len;
		siegsm_mutex_unlock(&lock);
		return 0;
	}
	status.starts++;
	pps_tries = 0;
	exchange(true);
	ret = power_up(atr);
	if (ret != 0)
		chv1_forget();
	/* A card started again after a failure: where layer23 left it (sim_apdu's recovery). */
	if (ret == 0 && !resetting && restore(NULL) != 0)
		siegsm_log(SIEGSM_LOG_WARN, "sim: the selection before the stop not restored");
	exchange(false);
	siegsm_mutex_unlock(&lock);
	return ret;
}

static void stopped(int err) {
	up = clock_stopped = false;
	status.state = SIM_OFF;
	status.err = err;
	log_change();
}

void sim_stop(void) {
	lock_take();
	if (!resetting) {
		simhw_off();
		sim_record_stop();
		stopped(0);
	}
	siegsm_mutex_unlock(&lock);
}

int sim_prepare_reset(uint32_t timeout_ms) {
	lock_prepare(true);
	if (!siegsm_mutex_timedlock(&lock, timeout_ms))
		return -ETIMEDOUT;
	int ret = simhw_prepare_reset();
	if (up) {
		stopped(ret);
		if (ret == 0)
			ret = 1;
	}
	siegsm_mutex_unlock(&lock);
	return ret;
}

void sim_test_lose_answers(unsigned int n) {
	simhw_lose_answers(n);
}

bool sim_up(void) {
	return up;
}

void sim_status(struct sim_status *out) {
	const volatile uint8_t *from = (const volatile uint8_t *)&status;
	uint8_t *to = (uint8_t *)out;

	/* By hand: os/bare has no memcpy. */
	lock_take();
	for (size_t i = 0; i < sizeof(status); i++)
		to[i] = from[i];
	siegsm_mutex_unlock(&lock);
}

/* ---- T=0 ---- */

static int get(uint8_t *b, uint32_t timeout_us) {
	return simhw_receive(b, timeout_us);
}

/* answered: the last byte before the card's turn (simhw_send()). */
static int put(uint8_t b, bool answered) {
	return simhw_send(b, (uint32_t)etu_us * 20u, answered);
}

/* Where an exchange stopped, for its failure line. */
enum apdu_step { STEP_HEADER, STEP_PROCEDURE, STEP_DATA_OUT, STEP_DATA_IN, STEP_SW2 };

static void apdu_failed(const uint8_t *apdu, int ret, enum apdu_step step, size_t out,
                        unsigned int nulls, uint64_t start, int last) {
	static const char *const STEPS[] = {"header", "procedure byte", "data out", "data in", "SW2"};
	struct simhw_counters c;

	simhw_counters(&c);
	siegsm_log(SIEGSM_LOG_WARN, "sim: apdu %02x %02x %02x %02x %02x failed %d at %s, in %u, nulls %u, "
	        "last %d, %lu us, pending %u%s", apdu[0], apdu[1], apdu[2], apdu[3], apdu[4], ret,
	        STEPS[step], (unsigned int)out, nulls, last, (unsigned long)(siegsm_time_us() - start),
	        c.pending, c.tx_busy ? ", tx busy" : "");
	siegsm_log(SIEGSM_LOG_WARN, "sim: line late %u worst %lu us, overruns %u/%u, parity %u, STAT 0x%lx "
	        "RIS 0x%lx", c.tx_late, (unsigned long)c.tx_worst_us, c.line_overruns,
	        c.ring_overruns, c.parity, (unsigned long)simhw_stat(), (unsigned long)simhw_ris());
	siegsm_log(SIEGSM_LOG_WARN, "sim: sends us %lu %lu %lu %lu %lu %lu %lu %lu",
	        (unsigned long)c.tx_hist[0], (unsigned long)c.tx_hist[1], (unsigned long)c.tx_hist[2],
	        (unsigned long)c.tx_hist[3], (unsigned long)c.tx_hist[4], (unsigned long)c.tx_hist[5],
	        (unsigned long)c.tx_hist[6], (unsigned long)c.tx_hist[7]);
}

/* One exchange, under the lock at the exchange's clock. */
static int transfer(const uint8_t *apdu, size_t len, uint8_t *resp, size_t max) {
	uint64_t work_start, now, start;
	size_t out = 0;
	unsigned int tx_rem, rx_rem, nulls = 0, idle = 0;
	enum apdu_step step = STEP_HEADER;
	uint8_t ins, b, sw1, sw2;
	int ret, last = -1;

	start = siegsm_time_us();

	ins = apdu[1];
	/* The header, then data to send (cases 3 and 4) or data to expect (case 2). */
	for (unsigned int i = 0; i < 5; i++) {
		ret = put(apdu[i], i == 4);
		if (ret != 0)
			goto out;
	}
	tx_rem = len > 5u + apdu[4] || (apdu[4] != 0 && len == 5u + apdu[4]) ? apdu[4] : 0;
	rx_rem = len == 5u ? apdu[4] : 0;
	work_start = siegsm_time_us();
	for (;;) {
		step = STEP_PROCEDURE;
		ret = get(&b, ANSWER_US);
		if (ret != 0)
			goto out;
		last = b;
		now = siegsm_time_us();
		if (b == 0x60) {
			/* Null byte: the card is working. */
			nulls++;
			if (now - work_start < WORK_MAX_US)
				continue;
			ret = -ETIMEDOUT;
			goto out;
		}
		if ((b == ins || b == (uint8_t)~ins) &&
		    ((!tx_rem && !rx_rem && ++idle > IDLE_ACKS_MAX) || now - start >= EXCHANGE_MAX_US)) {
			ret = -EIO;
			goto out;
		}
		if (b == ins) {
			work_start = now;
			step = STEP_DATA_OUT;
			while (tx_rem > 0) {
				ret = put(apdu[5 + apdu[4] - tx_rem], tx_rem == 1);
				if (ret != 0)
					goto out;
				tx_rem--;
			}
			step = STEP_DATA_IN;
			while (rx_rem > 0) {
				if (out + 2u >= max) {
					ret = -ENOSPC;
					goto out;
				}
				ret = get(resp + out, BYTE_US);
				if (ret != 0)
					goto out;
				last = resp[out];
				out++;
				rx_rem--;
			}
			continue;
		}
		if (b == (uint8_t)~ins) {
			work_start = now;
			if (tx_rem > 0) {
				step = STEP_DATA_OUT;
				ret = put(apdu[5 + apdu[4] - tx_rem], true);
				if (ret != 0)
					goto out;
				tx_rem--;
			} else if (rx_rem > 0) {
				step = STEP_DATA_IN;
				if (out + 2u >= max) {
					ret = -ENOSPC;
					goto out;
				}
				ret = get(resp + out, BYTE_US);
				if (ret != 0)
					goto out;
				last = resp[out];
				out++;
				rx_rem--;
			}
			continue;
		}
		/* The status: SW1 came, SW2 follows. */
		sw1 = b;
		step = STEP_SW2;
		ret = get(&sw2, BYTE_US);
		if (ret != 0)
			goto out;
		if (out + 2u > max) {
			ret = -ENOSPC;
			goto out;
		}
		resp[out++] = sw1;
		resp[out++] = sw2;
		ret = (int)out;
		goto out;
	}
out:
	sim_record_exchange(apdu, len, resp, ret, nulls, (uint32_t)(siegsm_time_us() - start));
	if (ret < 0)
		apdu_failed(apdu, ret, step, out, nulls, start, last);
	return ret;
}

/* ---- recovery ----
 * A failed exchange leaves the card out of step. It is reset and brought back to where the
 * successful commands left it, as layer23 believes it is: the DF path and the EF of the last
 * SELECTs (GSM 11.11 6.2: 3Fxx the MF, 7Fxx a DF under it, 5Fxx one level below, anything else
 * an EF), CHV1 verified again with the PIN that last passed or that an UNBLOCK set, and for a GET RESPONSE the command
 * whose response it fetches. The command is then sent again. Commands whose repetition could
 * cost a PIN try or count twice (VERIFY, CHANGE, DISABLE, ENABLE, UNBLOCK CHV; INCREASE) are
 * not repeated.
 *
 * The PIN is verified again only on the card that accepted it (its ICCID) and with all three
 * tries left. It is forgotten when the card was gone, and at the first PIN command that was
 * refused or not answered, this one included: then the user is asked (sim_take_pin_lost()).
 * CHANGE, DISABLE or ENABLE CHV refused (98 04, 98 08) say nothing against the accepted PIN, which
 * stays: with a try gone it isn't sent by itself. */

#define RECOVER_TRIES 2u
#define CHV_LEN       8u
#define CHV_TRIES     3u
#define EF_ICCID      0x2FE2u
#define ICCID_LEN     10u

static uint16_t sel_df[3] = {0x3F00u}; /* MF, DF, DF below it; 0 where unset */
static uint16_t sel_ef;
static uint8_t chv1[CHV_LEN];
static bool chv1_known;
static bool chv1_lost; /* until sim_take_pin_lost() */
static uint8_t iccid[ICCID_LEN];
static bool iccid_known;
static uint8_t prev[SIM_APDU_MAX]; /* the last successful command, for a GET RESPONSE */
static size_t prev_len;

/* EL71 A0CCB02C: bit 2 high, also when the clock may stop at no other level; bits 0 and 3 low. */
#define CLOCK_HIGH 0x04u
#define CLOCK_LOW  0x09u
#define CHV1_OFF   0x80u

static bool clock_may_stop(void) {
	return up && !clock_stopped && (characteristics & (CLOCK_HIGH | CLOCK_LOW)) != 0 &&
	       ((characteristics & CHV1_OFF) != 0 || chv1_known || (chv1_status & 0x0Fu) == 0);
}

int sim_clock_poll(void) {
	uint32_t idle = (uint32_t)(siegsm_time_us() / 1000u) - idle_since_ms;

	if (!clock_may_stop())
		return -1;
	if (idle < CLOCK_IDLE_MS)
		return (int)(CLOCK_IDLE_MS - idle);
	/* Held: an exchange goes on. */
	if (!siegsm_mutex_timedlock(&lock, 0))
		return (int)CLOCK_IDLE_MS;
	idle = (uint32_t)(siegsm_time_us() / 1000u) - idle_since_ms;
	bool stop = idle >= CLOCK_IDLE_MS && clock_may_stop() && !resetting;
	if (stop) {
		simhw_clock_stop((characteristics & CLOCK_HIGH) != 0);
		clock_stopped = true;
		sim_record_clock_stop();
	}
	siegsm_mutex_unlock(&lock);
	return stop ? -1 : (int)CLOCK_IDLE_MS;
}

void sim_info(struct sim_info *out) {
	struct simhw_counters c;

	sim_record_read(out);
	simhw_counters(&c);
	out->parity += c.parity;
	out->overruns = c.line_overruns + c.ring_overruns;
	out->up &= up;
	out->clock_stopped = clock_stopped;
	/* The record's: a reset to repair clears card.c's until the next SELECT. */
	out->pin_open = out->up && ((out->characteristics & CHV1_OFF) != 0 || chv1_known);
}

/* A directory's answer to STATUS or to the GET RESPONSE after its SELECT. */
static void note_directory(uint8_t ins, const uint8_t *resp, size_t n) {
	if ((ins == 0xF2 || (ins == 0xC0 && prev_len > 1 && prev[1] == 0xA4)) && n > 18 &&
	    (resp[6] == 1 || resp[6] == 2)) {
		characteristics = resp[13];
		chv1_status = resp[18];
	}
}

static bool repeatable(uint8_t ins) {
	return ins != 0x20 && ins != 0x24 && ins != 0x26 && ins != 0x28 && ins != 0x2C &&
	       ins != 0x32;
}

static bool status_ok(uint8_t sw1) {
	return sw1 == 0x90 || sw1 == 0x91 || sw1 == 0x9E || sw1 == 0x9F;
}

static void chv1_forget(void) {
	if (chv1_known)
		chv1_lost = true;
	chv1_known = false;
	memset(chv1, 0, sizeof(chv1));
}

bool sim_take_pin_lost(void) {
	siegsm_irqstate_t state = siegsm_irq_save();
	bool lost = chv1_lost;

	chv1_lost = false;
	siegsm_irq_restore(state);
	return lost;
}

/* VERIFY, CHANGE, DISABLE, ENABLE or UNBLOCK of CHV1, which UNBLOCK names 0. */
static bool chv1_command(const uint8_t *apdu) {
	uint8_t ins = apdu[1];

	return ins == 0x2C ? apdu[3] == 0 :
	       (ins == 0x20 || ins == 0x24 || ins == 0x26 || ins == 0x28) && apdu[3] == 1;
}

/* CHANGE, DISABLE or ENABLE CHV1 refused: the PIN that opened the card is still the right one. */
static bool chv1_stands(uint8_t ins, const uint8_t *resp, int n) {
	return (ins == 0x24 || ins == 0x26 || ins == 0x28) && n == 2 && resp[0] == 0x98 && resp[1] != 0x40;
}

/* What a successful exchange changed in the card's state. */
static void note(const uint8_t *apdu, size_t len, const uint8_t *resp, int n) {
	uint8_t ins = apdu[1];

	if (!status_ok(resp[n - 2]))
		return;
	note_directory(ins, resp, (size_t)n - 2);
	if (ins == 0xA4 && len == 7) {
		uint16_t fid = (uint16_t)(apdu[5] << 8 | apdu[6]);

		if (apdu[5] == 0x3F) {
			sel_df[1] = sel_df[2] = 0;
			sel_ef = 0;
		} else if (apdu[5] == 0x7F) {
			sel_df[1] = fid;
			sel_df[2] = 0;
			sel_ef = 0;
		} else if (apdu[5] == 0x5F && sel_df[1] != 0) {
			sel_df[2] = fid;
			sel_ef = 0;
		} else {
			sel_ef = fid;
		}
	} else if (ins == 0x20 && apdu[3] == 0x01 && len == 5u + CHV_LEN) {
		for (unsigned int i = 0; i < CHV_LEN; i++)
			chv1[i] = apdu[5 + i];
		chv1_known = true;
	} else if (chv1_command(apdu) && len == 5u + 2u * CHV_LEN) {
		/* CHANGE CHV1 and UNBLOCK CHV1 set the PIN after the old one or the PUK. */
		for (unsigned int i = 0; i < CHV_LEN; i++)
			chv1[i] = apdu[5 + CHV_LEN + i];
		chv1_known = true;
	} else if (ins == 0x28 && len == 5u + CHV_LEN) {
		/* ENABLE CHV1: from the next reset on the card asks for this PIN. */
		for (unsigned int i = 0; i < CHV_LEN; i++)
			chv1[i] = apdu[5 + i];
		chv1_known = true;
	} else if (ins == 0x26) {
		chv1_known = false;
	} else if (ins == 0xB0 && sel_ef == EF_ICCID && apdu[2] == 0 && apdu[3] == 0 &&
	           n == (int)ICCID_LEN + 2) {
		if (iccid_known && memcmp(iccid, resp, ICCID_LEN) != 0)
			chv1_known = false;
		memcpy(iccid, resp, ICCID_LEN);
		iccid_known = true;
	}
	if (ins != 0xC0 && repeatable(ins)) {
		for (size_t i = 0; i < len; i++)
			prev[i] = apdu[i];
		prev_len = len;
	} else if (ins != 0xC0) {
		prev_len = 0;
	}
}

/* An exchange of the recovery, which must end in a success status. */
static int replay(const uint8_t *apdu, size_t len) {
	uint8_t resp[SIM_APDU_MAX + 2];
	int n = transfer(apdu, len, resp, sizeof(resp));

	return n < 0 ? n : n >= 2 && status_ok(resp[n - 2]) ? 0 : -EPROTO;
}

/* At the MF after a reset: 1 when this is the card that accepted the PIN and all its tries are left,
 * 0 when not, or a negative errno. It ends at the MF again. */
static int chv1_allowed(void) {
	static const uint8_t select_iccid[] = {0xA0, 0xA4, 0, 0, 2, EF_ICCID >> 8, EF_ICCID & 0xFF};
	static const uint8_t read[] = {0xA0, 0xB0, 0, 0, ICCID_LEN};
	static const uint8_t select_mf[] = {0xA0, 0xA4, 0, 0, 2, 0x3F, 0x00};
	static const uint8_t response[] = {0xA0, 0xC0, 0, 0, 22};
	uint8_t resp[SIM_APDU_MAX + 2];
	int ret;

	if (!iccid_known)
		return 0;
	ret = replay(select_iccid, sizeof(select_iccid));
	if (ret == 0) {
		ret = transfer(read, sizeof(read), resp, sizeof(resp));
		if (ret >= 0)
			ret = ret == (int)ICCID_LEN + 2 && status_ok(resp[ret - 2]) &&
			      memcmp(resp, iccid, ICCID_LEN) == 0 ? 0 : -EPROTO;
	}
	if (ret == 0)
		ret = replay(select_mf, sizeof(select_mf));
	if (ret == 0)
		ret = transfer(response, sizeof(response), resp, sizeof(resp));
	if (ret < 0)
		return ret == -EPROTO ? 0 : ret;
	return ret == 22 + 2 && status_ok(resp[22]) && (resp[18] & 0x0F) == CHV_TRIES;
}

/* The accepted PIN once more. The stock has no such replay: it asks the user after every start of
 * the card (doc/hw/sim.md, step 8). 0 as well when the card goes on without it. */
static int chv1_again(void) {
	uint8_t verify[5 + CHV_LEN] = {0xA0, 0x20, 0x00, 0x01, CHV_LEN};
	int ret = chv1_allowed();

	if (ret < 0)
		return ret;
	if (ret > 0) {
		memcpy(verify + 5, chv1, CHV_LEN);
		ret = replay(verify, sizeof(verify));
		memset(verify, 0, sizeof(verify));
		if (ret == 0)
			return 0;
	}
	chv1_forget();
	siegsm_log(SIEGSM_LOG_WARN, "sim: reset, the PIN is needed again (%d)", ret);
	return ret == -EPROTO ? 0 : ret;
}

static int restore(const uint8_t *apdu) {
	uint8_t select[7] = {0xA0, 0xA4, 0x00, 0x00, 0x02, 0, 0};
	uint16_t path[] = {sel_df[1], sel_df[2], sel_ef};
	/* After the reset the card is at the MF. */
	int ret = chv1_known ? chv1_again() : 0;

	for (unsigned int i = 0; i < 3 && ret == 0; i++) {
		if (path[i] == 0)
			continue;
		select[5] = (uint8_t)(path[i] >> 8);
		select[6] = (uint8_t)path[i];
		ret = replay(select, sizeof(select));
	}
	if (ret == 0 && apdu != NULL && apdu[1] == 0xC0)
		ret = prev_len > 0 ? replay(prev, prev_len) : -ENOENT;
	return ret;
}

static int recover(const uint8_t *apdu, size_t len, uint8_t *resp, size_t max, int ret) {
	struct sim_atr atr;

	for (unsigned int n = 1; !resetting && n <= RECOVER_TRIES && repeatable(apdu[1]); n++) {
		int r;

		sim_record_reset(ret);
		simhw_off();
		siegsm_msleep(RETRY_MS);
		r = power_up(&atr);
		if (r != 0) {
			chv1_forget();
			siegsm_log(SIEGSM_LOG_WARN, "sim: reset after %d: no card (%d)", ret, r);
			return ret;
		}
		if (resetting)
			return ret;
		r = restore(apdu);
		if (r == 0 && !resetting)
			r = transfer(apdu, len, resp, max);
		siegsm_log(r < 0 ? SIEGSM_LOG_WARN : SIEGSM_LOG_INFO,
		        "sim: reset after %d, path %04x/%04x/%04x ef %04x%s, again %d: %d, ETU %u", ret,
		        sel_df[0], sel_df[1], sel_df[2], sel_ef, chv1_known ? " chv1" : "", n, r, status.etu);
		if (r >= 0) {
			status.recoveries++;
			return r;
		}
		/* The card answers, but not as before the reset: a second reset won't change that. */
		if (r == -EPROTO || r == -ENOENT)
			break;
	}
	return ret;
}

/* 9E and 9F leave what an earlier answer told. */
static void note_proactive(uint8_t sw1, uint8_t sw2) {
	if (sw1 == 0x91)
		proactive = sw2;
	else if (sw1 == 0x90)
		proactive = 0;
}

/* The data of an ENVELOPE's answer, then its status word again. */
static int envelope_response(uint8_t *resp, size_t max) {
	uint8_t sw1 = resp[0], sw2 = resp[1];
	const uint8_t get[] = {0xA0, 0xC0, 0, 0, sw2};
	int n = max >= sw2 + 2u ? transfer(get, sizeof(get), resp, max) : -ENOSPC;

	if (n != sw2 + 2 || !status_ok(resp[sw2])) {
		/* "Technical problem": the message is not repeated for its answer. */
		resp[0] = 0x6F;
		resp[1] = 0;
		return 2;
	}
	note_proactive(resp[sw2], resp[sw2 + 1]);
	resp[sw2] = sw1;
	resp[sw2 + 1] = sw2;
	return n;
}

static bool response_due;
static uint64_t response_us;

/* TERMINAL PROFILE, FETCH, TERMINAL RESPONSE and ENVELOPE: only stk.c sends them. */
static bool toolkit(uint8_t ins) {
	return ins == 0x10 || ins == 0x12 || ins == 0x14 || ins == 0xC2;
}

/* The lock. The card drops a response (9F xx) at any command but GET RESPONSE, so a command of
 * the Toolkit, from its own thread, lets the stack fetch it first: without the lock, so that
 * the stack never waits for the Toolkit. */
static int lock_for(uint8_t ins) {
	for (unsigned int waited = 0;; waited += MENU_POLL_MS) {
		lock_take();
		if (!toolkit(ins) || !response_due ||
		    siegsm_time_us() - response_us >= RESPONSE_MAX_MS * 1000u)
			return 0;
		siegsm_mutex_unlock(&lock);
		if (waited >= MENU_WAIT_MS)
			return -EBUSY;
		siegsm_msleep(MENU_POLL_MS);
	}
}

int sim_apdu(const uint8_t *apdu, size_t len, uint8_t *resp, size_t max) {
	int ret;

	/* Case 1 and 2: the header alone. Case 3: P3 data bytes. Case 4: those and Le. */
	if (len < 5 || len > SIM_APDU_MAX || (len != 5u && len != 5u + apdu[4] &&
	    len != 5u + apdu[4] + 1u) || (len != 5u && apdu[4] == 0))
		return -EINVAL;
	ret = lock_for(apdu[1]);
	if (ret != 0)
		return ret;
	if (!up || resetting) {
		siegsm_mutex_unlock(&lock);
		return -ENOTCONN;
	}
	exchange(true);
	struct simhw_counters before;
	bool fast = status.etu < SIMHW_ETU_DEFAULT;

	if (fast)
		simhw_counters(&before);
	ret = transfer(apdu, len, resp, max);
	if (!resetting && (ret == -ETIMEDOUT || ret == -EIO)) {
		/* A line overrun at the negotiated rate loses a byte. Go straight to
		 * default PPS on recovery. A silent card still gets the normal retries. */
		if (fast && pps_tries < 2u) {
			struct simhw_counters after;

			simhw_counters(&after);
			if (after.line_overruns != before.line_overruns)
				pps_tries = 2;
		}
		sim_record_failed(apdu, ret);
		ret = recover(apdu, len, resp, max, ret);
		sim_record_repair(ret >= 0, up);
	}
	if (chv1_command(apdu) && (ret < 2 || !status_ok(resp[ret - 2])) && !chv1_stands(apdu[1], resp, ret))
		chv1_forget();
	if (ret >= 2) {
		note(apdu, len, resp, ret);
		if (apdu[1] == 0x12)
			proactive = 0;
		else
			note_proactive(resp[ret - 2], resp[ret - 1]);
		if (apdu[1] == 0xC2 && ret == 2 && (resp[0] == 0x9E || resp[0] == 0x9F) && resp[1])
			ret = envelope_response(resp, max);
	}
	if (!toolkit(apdu[1])) {
		response_due = ret == 2 && resp[0] == 0x9F;
		response_us = siegsm_time_us();
	}
	exchange(false);
	siegsm_mutex_unlock(&lock);
	return ret;
}
