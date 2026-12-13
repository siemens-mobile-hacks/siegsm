/* SPDX-License-Identifier: MIT */
/*
 * The SIM module's line in character mode (doc/hw/gsm-l1-calibration.md facts 10-15) and the
 * card's supply (doc/hw/sim.md): every sequence is the stock's, in the stock's order. One ETU is
 * 4 x BRF card clocks; the stock's BRF is 93 (372 clocks) at the reset, then one of its three
 * rates (doc/hw/sim.md facts 23-24). A byte takes about 12 ETU on the line plus TXSPC extra ETU;
 * the timeouts are the callers'. Each byte sent or received raises the module's OK interrupt, as
 * the stock has it for the ATR and the PPS (fact 15): the handler takes a received byte from RXB
 * into a ring at once, so the reader may be held off for many bytes without an overrun.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <hal/os.h>
#include <hal/pmic.h>
#include <hal/sim.h>
#include <peripheral/pmic/D1094XX.h>
#include <pmb887x.h>

#define EVENTS (SIM_IRQEN_ENOKINT | SIM_IRQEN_ENPAR | SIM_IRQEN_ENOVR)
#define FLAGS (SIM_ICR_ERR | SIM_ICR_IN | SIM_ICR_OK)
/* The stock's interrupt mask (fact 12). */
#define INTERRUPTS (SIM_IMSC_ERR | SIM_IMSC_OK)
/* A power of two; more than the longest answer (256 data bytes, the status, procedure bytes). */
#define RX_SIZE 512u

/* doc/hw/sim.md fact 1: the card's regulator (the bsp calls it audio regulator A) and its mode
 * bit for the stock's voltage code 10. */
#define SUPPLY_ON D1094XX_SUPPLY_ENABLE_1_VAUDREGA_EN
#define SUPPLY_MODE_ON D1094XX_SUPPLY_MODE_VAUDREGA_MODE
/* RAM boot writes only the stock's whole values for the PMIC type (pmic-stock-writes.md; pmic.md
 * fact 28): card on, card off. */
#define SUPPLIES_CARD_ON  (hal_pmic_stock()->supplies_card_on)
#define SUPPLIES_CARD_OFF (hal_pmic_stock()->supplies_card_off)

/* doc/hw/sim.md facts 5-6, 8. */
#define SUPPLY_TO_IO_US 255u
#define CLOCK_TO_UART_US 100u
/* The stock's 13.8 ms (three 4.615 ms ticks), rounded up: a longer reset does no harm. */
#define RESET_LOW_MS 14u
#define OFF_STEP_US 10u

static volatile unsigned int parity_errors, line_overruns, ring_overruns;
static volatile uint8_t rx[RX_SIZE];
static volatile uint32_t rx_in, rx_out;
static volatile bool tx_busy, tx_ambiguous, overrun, irq_on, lose_next;
static volatile uint16_t events;
static volatile unsigned int lose_answers;
static volatile uint64_t tx_start;
static volatile uint32_t tx_late_us, tx_worst_us;
static volatile unsigned int tx_late, tx_count;
static volatile uint32_t tx_hist[8];
static hal_sem_t event;
static struct hal_sim_diag diag;

/* A sent byte's OK comes 12 + TXSPC ETU after the write (14 or 15 at the stock's rates); the
 * card's answer is complete 26 ETU after the write at the earliest (ISO 7816-3 7.2: 16 ETU from
 * our start bit to its, then its 10). An OK taken this late may be both. */
#define TX_AMBIGUOUS_ETU 22u
/* Up to this ETU, the answered byte's OK is waited for with IRQ masked: 14 ETU, 138 us at 32
 * clocks per ETU (the default rate's 15 ETU, 1.7 ms, are left to the interrupt). */
#define TX_MASKED_ETU_US 20u

/* One event from the module; in its interrupt handler, or with IRQ masked. */
static void service(void) {
	uint32_t ris = SIM_RIS;

	if ((ris & (SIM_RIS_ERR | SIM_RIS_OK)) != 0)
		events++;
	if ((ris & SIM_RIS_ERR) != 0) {
		/* As the line had it before: an error drops the byte's OK with it. */
		uint32_t stat = SIM_STAT;

		SIM_ICR = FLAGS;
		if ((stat & SIM_STAT_OVRRUN) != 0) {
			overrun = true;
			line_overruns++;
		} else
			parity_errors++;
	} else if ((ris & SIM_RIS_OK) != 0) {
		SIM_ICR = SIM_ICR_OK;
		if (tx_busy) {
			uint32_t took = (uint32_t)(hal_time_us() - tx_start);

			tx_busy = false;
			tx_hist[tx_count++ % 8u] = took;
			if (took > tx_worst_us)
				tx_worst_us = took;
			if (took >= tx_late_us) {
				tx_late++;
				tx_ambiguous = true;
			}
		} else if (lose_next) {
			lose_next = false;
		} else if (rx_in - rx_out < RX_SIZE) {
			rx[rx_in % RX_SIZE] = (uint8_t)SIM_RXB;
			rx_in++;
		} else {
			(void)SIM_RXB;
			overrun = true;
			ring_overruns++;
		}
	} else {
		return;
	}
	if (irq_on)
		hal_sem_post(&event);
}

static void sim_irq(int irq, void *arg) {
	(void)irq;
	(void)arg;
	service();
}

/* Waits up to us for the next event: on the interrupt's semaphore, or polling without one. */
static void wait_event(uint32_t us) {
	if (irq_on) {
		hal_sem_timedwait(&event, (us + 999u) / 1000u);
		return;
	}
	hal_irqstate_t state = hal_irq_save();
	service();
	hal_irq_restore(state);
}

static void flush(void) {
	hal_irqstate_t state = hal_irq_save();

	SIM_ICR = FLAGS;
	rx_out = rx_in;
	tx_busy = overrun = lose_next = false;
	hal_irq_restore(state);
}

void hal_sim_init(void) {
	static bool ready;

	SIM_CLC = 4u << MOD_CLC_RMC_SHIFT;
	SIM_IRQEN = EVENTS;
	SIM_IMSC = 0;
	flush();
	if (!ready) {
		hal_sem_init(&event, 0);
		irq_on = hal_irq_attach(VIC_SIM_OK_IRQ, sim_irq, 0) == 0 &&
		         hal_irq_attach(VIC_SIM_ERR_IRQ, sim_irq, 0) == 0;
		if (irq_on) {
			hal_irq_enable(VIC_SIM_OK_IRQ);
			hal_irq_enable(VIC_SIM_ERR_IRQ);
		}
		ready = true;
	}
	SIM_IMSC = INTERRUPTS;
}

static int supply(bool on) {
	int ret = hal_pmic_init();

	if (ret == 0 && on)
		ret = hal_pmic_update(D1094XX_SUPPLY_MODE, SUPPLY_MODE_ON, SUPPLY_MODE_ON);
	if (ret != 0)
		return ret;
#ifdef FW89_RAMBOOT
	return hal_pmic_write(D1094XX_SUPPLY_ENABLE_1, on ? SUPPLIES_CARD_ON : SUPPLIES_CARD_OFF);
#else
	return hal_pmic_update(D1094XX_SUPPLY_ENABLE_1, SUPPLY_ON, on ? SUPPLY_ON : 0);
#endif
}

static int16_t read_back(uint8_t reg) {
	uint8_t v;
	int ret = hal_pmic_read(reg, &v);

	return (int16_t)(ret < 0 ? ret : v);
}

int hal_sim_activate(void) {
	int ret;

	parity_errors = 0;
	events = 0;
	SIM_CLC = 4u << MOD_CLC_RMC_SHIFT;
	SIM_CON = SIM_CON_SIMEN;
	SIM_BRF = HAL_SIM_ETU_DEFAULT / 4u;
	ret = supply(true);
	hal_udelay(SUPPLY_TO_IO_US);
	SIM_CON |= SIM_CON_SIMIOL | SIM_CON_ERROFF;
	SIM_IRQEN = EVENTS;
	flush();
	SIM_CON |= SIM_CON_SIMON;
	hal_udelay(CLOCK_TO_UART_US);
	SIM_CON |= SIM_CON_UARTON;
	diag.supply = read_back(D1094XX_SUPPLY_ENABLE_1);
	diag.mode = read_back(D1094XX_SUPPLY_MODE);
	hal_msleep(RESET_LOW_MS);
	/* Whatever the receiver took in while the card was held in reset is counted and dropped. */
	hal_irqstate_t state = hal_irq_save();
	service();
	diag.reset_bytes = (uint16_t)(rx_in - rx_out);
	diag.reset_errors = (uint16_t)(parity_errors + (overrun ? 1u : 0u));
	parity_errors = 0;
	hal_irq_restore(state);
	SIM_CON &= ~SIM_CON_UARTON;
	flush();
	SIM_CON |= SIM_CON_UARTON;
	SIM_CON |= SIM_CON_SIMRST;
	diag.con = SIM_CON;
	return ret;
}

void hal_sim_diag(struct hal_sim_diag *out) {
	*out = diag;
	out->events = events;
}

void hal_sim_inverse(bool inverse) {
	if (inverse)
		SIM_CON |= SIM_CON_INCON;
	else
		SIM_CON &= ~SIM_CON_INCON;
}

void hal_sim_error_signal(bool on) {
	if (on)
		SIM_CON &= ~SIM_CON_ERROFF;
	else
		SIM_CON |= SIM_CON_ERROFF;
}

/* doc/hw/sim.md fact 24: FUN_a0578dcc's table, in its order of writes. */
static const struct {
	uint8_t brf, txspc, rxspc;
} RATES[] = {
        [HAL_SIM_RATE_372] = {0x5Du, 3u, 0x28u},
        [HAL_SIM_RATE_64] = {0x10u, 2u, 0xFFu},
        [HAL_SIM_RATE_32] = {0x08u, 2u, 0xFFu},
};

void hal_sim_rate(enum hal_sim_rate rate) {
	SIM_BRF = (SIM_BRF & ~SIM_BRF_BRF) | RATES[rate].brf;
	SIM_TXSPC = (SIM_TXSPC & ~SIM_TXSPC_TXSPC) | RATES[rate].txspc;
	SIM_RXSPC = (SIM_RXSPC & ~SIM_RXSPC_RXSPC) | RATES[rate].rxspc;
}

unsigned int hal_sim_rate_clocks(enum hal_sim_rate rate) {
	return 4u * RATES[rate].brf;
}

unsigned int hal_sim_etu_us(void) {
	return (4u * (SIM_BRF & SIM_BRF_BRF) * 1000000u + HAL_SIM_CLOCK_HZ / 2u) / HAL_SIM_CLOCK_HZ;
}

/* -EIO for an overrun since the last call (a byte was lost), else 0. */
static int take_overrun(void) {
	hal_irqstate_t state = hal_irq_save();
	bool lost = overrun;

	overrun = false;
	hal_irq_restore(state);
	return lost ? -EIO : 0;
}

/* With IRQ masked: the write, after a received byte's pending event is taken, so that the next
 * OK is the send's. */
static void tx_begin(uint8_t byte, bool answered) {
	service();
	if (answered && lose_answers > 0) {
		lose_answers--;
		lose_next = true;
	}
	tx_busy = true;
	tx_ambiguous = false;
	tx_late_us = TX_AMBIGUOUS_ETU * hal_sim_etu_us();
	tx_start = hal_time_us();
	SIM_TXB = byte;
}

static int tx_end(int ret, bool answered) {
	tx_busy = false;
	if (ret == 0 && answered && tx_ambiguous)
		return -EIO;
	return ret;
}

/* The answered byte at a fast rate: its OK is taken as soon as it comes, so the card's answer
 * always raises an OK of its own. */
static int send_masked(uint8_t byte, uint32_t timeout_us) {
	hal_irqstate_t state = hal_irq_save();
	int ret = 0;

	tx_begin(byte, true);
	for (;;) {
		uint64_t waited = hal_time_us() - tx_start;

		service();
		if (overrun || !tx_busy)
			break;
		if (waited >= timeout_us) {
			ret = -ETIMEDOUT;
			break;
		}
	}
	hal_irq_restore(state);
	if (ret == 0)
		ret = take_overrun();
	return tx_end(ret, true);
}

int hal_sim_send(uint8_t byte, uint32_t timeout_us, bool answered) {
	uint64_t start;
	hal_irqstate_t state;

	if (answered && hal_sim_etu_us() <= TX_MASKED_ETU_US)
		return send_masked(byte, timeout_us);
	start = hal_time_us();
	state = hal_irq_save();
	tx_begin(byte, answered);
	hal_irq_restore(state);
	/* A parity error the card signals makes the line repeat the byte: the OK comes later. */
	for (;;) {
		int ret = take_overrun();
		uint64_t waited = hal_time_us() - start;

		if (ret == 0 && !tx_busy)
			return tx_end(0, answered);
		if (ret != 0 || waited >= timeout_us)
			return tx_end(ret != 0 ? ret : -ETIMEDOUT, answered);
		wait_event((uint32_t)(timeout_us - waited));
	}
}

int hal_sim_receive(uint8_t *byte, uint32_t timeout_us) {
	uint64_t start = hal_time_us();

	/* A byte with a parity error isn't kept: the sender repeats it. */
	for (;;) {
		int ret = take_overrun();
		uint64_t waited = hal_time_us() - start;

		if (ret != 0)
			return ret;
		if (rx_out != rx_in) {
			*byte = rx[rx_out % RX_SIZE];
			rx_out++;
			return 0;
		}
		if (waited >= timeout_us)
			return -ETIMEDOUT;
		wait_event((uint32_t)(timeout_us - waited));
	}
}

unsigned int hal_sim_parity_errors(void) {
	return parity_errors;
}

void hal_sim_lose_answers(unsigned int n) {
	lose_answers = n;
}

void hal_sim_counters(struct hal_sim_counters *out) {
	out->parity = parity_errors;
	out->line_overruns = line_overruns;
	out->ring_overruns = ring_overruns;
	out->pending = rx_in - rx_out;
	out->tx_busy = tx_busy;
	out->tx_late = tx_late;
	out->tx_worst_us = tx_worst_us;
	for (unsigned int i = 0; i < 8u; i++)
		out->tx_hist[i] = tx_hist[(tx_count + i) % 8u];
}

uint32_t hal_sim_stat(void) {
	return SIM_STAT;
}

uint32_t hal_sim_ris(void) {
	return SIM_RIS;
}

static int deactivate(void) {
	SIM_CON &= ~SIM_CON_UARTON;
	SIM_CON &= ~SIM_CON_SIMRST;
	hal_udelay(OFF_STEP_US);
	SIM_CON &= ~SIM_CON_SIMON;
	hal_udelay(OFF_STEP_US);
	SIM_CON &= ~SIM_CON_SIMIOL;
	int ret = supply(false);
	SIM_CON = 0;
	flush();
	SIM_CLC = (4u << MOD_CLC_RMC_SHIFT) | MOD_CLC_DISR;
	return ret;
}

void hal_sim_off(void) {
	deactivate();
}

int hal_sim_prepare_reset(void) {
	int ret = hal_pmic_inhibit_sim();
	if (ret == 0)
		ret = deactivate();
	if (ret < 0)
		return ret;
	int16_t value = read_back(D1094XX_SUPPLY_ENABLE_1);
	if (value < 0)
		return value;
	return (value & SUPPLY_ON) ? -EIO : 0;
}
