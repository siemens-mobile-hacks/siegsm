/* SPDX-License-Identifier: MIT */
/*
 * The TPU's registers (doc/hw/gsm-l1.md): the counter set-up and interrupt acknowledge are the
 * stock firmware's (facts 1-3, 9, 10); the event and telegram word layouts are facts 4 and 7, as
 * the bsp's unit/dsp/hle/gsm-l1 writes them.
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <hal/tpu.h>
#include <pmb887x.h>

#define RAM_WORDS      1024u
#define RF_RAM         64u /* first RF control RAM word */
#define SLOT_WORDS     4u
#define RAMP_RAM       224u /* after the 40 telegram slots */
#define RAMP_RUN       18u  /* a zero, 16 values, a zero */
#define EVENT_WORDS    3u
#define SRC0_ACK (MOD_SRC_CLRR)

static volatile uint32_t late_frame, late_mid, late_commit;
static volatile uint32_t first_late_mid;

void hal_tpu_first_late_mid(uint16_t *tick, uint16_t *scheduled) {
	uint32_t sample = first_late_mid;
	*tick = (uint16_t)sample;
	*scheduled = (uint16_t)(sample >> 16);
}

void hal_tpu_late_counts(uint32_t *frame, uint32_t *mid, uint32_t *commit) {
	*frame = late_frame;
	*mid = late_mid;
	*commit = late_commit;
}

void hal_tpu_init(uint32_t ticks) {
	late_frame = late_mid = late_commit = first_late_mid = 0;
	TPU_CLC = 1u << MOD_CLC_RMC_SHIFT;
	TPU_RFCON1 = TPU_RFCON1_STBSEL_ACTIVE_HIGH;
	TPU_RFCON2 = 0;
	for (unsigned int i = 0; i < RAM_WORDS; i++)
		TPU_RAM(i) = 0;
	TPU_GSMCLK1 = 1u << TPU_GSMCLK1_K_SHIFT;
	TPU_GSMCLK2 = 4u << TPU_GSMCLK2_L_SHIFT;
	TPU_GSMCLK3 = TPU_GSMCLK3_INIT;
	TPU_OVERFLOW = ticks - 1u;
	TPU_OFFSET = 0;
	TPU_INT(0) = 0;
	TPU_SRC(0) = MOD_SRC_CLRR | MOD_SRC_SRE;
}

void hal_tpu_start(void) {
	TPU_PARAM = TPU_PARAM_TINI | TPU_PARAM_FDIS;
}

void hal_tpu_stop(void) {
	TPU_PARAM = 0;
	TPU_SRC(0) = MOD_SRC_CLRR;
}

void hal_tpu_publish(unsigned int bank, const struct hal_tpu_event *events, size_t n,
        uint32_t groups) {
	unsigned int first = bank ? HAL_TPU_BANK1_FIRST : 0;

	if (bank >= HAL_TPU_BANKS || n > HAL_TPU_MAX_EVENTS)
		return;
	for (size_t i = 0; i < n; i++) {
		uint32_t trig = events[i].triggers;
		unsigned int slot = trig & 0x3Fu;
		/* Triggers 8..27 of bank 1 are slots 20..39 (fact 7). */
		if (bank && slot >= 8u && slot < 8u + HAL_TPU_RF_SLOTS)
			trig += HAL_TPU_RF_SLOTS;
		unsigned int w = 512u + first + i * EVENT_WORDS;

		TPU_RAM(w) = events[i].op | (uint32_t)events[i].group << 9 | ((trig >> 16) & 0x1FFu);
		TPU_RAM(w + 1) = events[i].tick | (uint32_t)((trig >> 25) & 1u) << 15;
		TPU_RAM(w + 2) = trig & 0xFFFFu;
	}
	if (hal_tpu_commit_late(TPU_COUNTER, TPU_OVERFLOW))
		late_commit++;
	TPU_EAPT = first + n * EVENT_WORDS;
	TPU_EAPB = first;
	TPU_TGER = groups;
}

void hal_tpu_slot(unsigned int bank, unsigned int slot, uint32_t telegram, unsigned int bytes) {
	unsigned int w = RF_RAM + (bank * HAL_TPU_RF_SLOTS + slot) * SLOT_WORDS;

	if (bank >= HAL_TPU_BANKS || slot >= HAL_TPU_RF_SLOTS || bytes < 1 || bytes > 3)
		return;
	/* Control: bits 5:4 = bytes - 1, strobe 0, bit 9 MSB first (fact 7). */
	TPU_RAM(w) = 0x0300u | (bytes - 1u) << 4;
	for (unsigned int i = 0; i < 3; i++)
		TPU_RAM(w + 1 + i) = i < bytes ? (telegram >> (8 * (bytes - 1 - i))) & 0xFFu : 0;
}

void hal_tpu_slot_disable(unsigned int bank, unsigned int slot) {
	/* R4 = 0: what the stock sends at the end of every receive window, harmless on its own. */
	hal_tpu_slot(bank, slot, 4u, 1);
}

void hal_tpu_ramp(const uint16_t up[HAL_TPU_RAMP_STEPS], const uint16_t down[HAL_TPU_RAMP_STEPS]) {
	TPU_RAM(RAMP_RAM) = 0;
	TPU_RAM(RAMP_RAM + RAMP_RUN) = 0;
	for (unsigned int i = 0; i < HAL_TPU_RAMP_STEPS; i++) {
		TPU_RAM(RAMP_RAM + 1 + i) = up[i];
		TPU_RAM(RAMP_RAM + RAMP_RUN + 1 + i) = down[i];
	}
	TPU_RAM(RAMP_RAM + 1 + HAL_TPU_RAMP_STEPS) = 0;
	TPU_RAM(RAMP_RAM + RAMP_RUN + 1 + HAL_TPU_RAMP_STEPS) = 0;
}

void hal_tpu_frame_ticks(uint32_t ticks) {
	if (ticks >= 1u && ticks <= 0x7FFFu)
		TPU_CORRECTION = ticks - 1u;
}

uint16_t hal_tpu_counter(void) {
	return (uint16_t)TPU_COUNTER;
}

static hal_irq_handler_t frame_handler;
static void *frame_arg;

static void on_frame(int irq, void *arg) {
	(void)irq;
	(void)arg;
	TPU_SRC(0) = TPU_SRC(0) | SRC0_ACK;
	if (frame_handler)
		frame_handler(irq, frame_arg);
	if (hal_tpu_frame_late(TPU_COUNTER))
		late_frame++;
}

int hal_tpu_irq_attach(hal_irq_handler_t handler, void *arg, unsigned int priority) {
	if (handler == NULL)
		return -EINVAL;
	frame_handler = handler;
	frame_arg = arg;
	int ret = hal_irq_attach(VIC_TPU_INT0_IRQ, on_frame, NULL);

	if (ret < 0)
		return ret;
	return hal_irq_set_prio(VIC_TPU_INT0_IRQ, priority);
}

void hal_tpu_irq_enable(bool enable) {
	if (enable)
		hal_irq_enable(VIC_TPU_INT0_IRQ);
	else
		hal_irq_disable(VIC_TPU_INT0_IRQ);
}

static hal_irq_handler_t mid_handler;
static void *mid_arg;

static void on_mid(int irq, void *arg) {
	(void)irq;
	(void)arg;
	TPU_SRC(1) = TPU_SRC(1) | SRC0_ACK;
	uint32_t tick = TPU_COUNTER;
	uint32_t scheduled = TPU_INT(1);
	if (hal_tpu_mid_late(tick, scheduled)) {
		if (!late_mid)
			first_late_mid = (scheduled << 16) | (uint16_t)tick;
		late_mid++;
	}
	if (mid_handler)
		mid_handler(irq, mid_arg);
}

int hal_tpu_mid_irq_attach(hal_irq_handler_t handler, void *arg, unsigned int priority) {
	if (handler == NULL)
		return -EINVAL;
	mid_handler = handler;
	mid_arg = arg;
	TPU_SRC(1) = MOD_SRC_CLRR | MOD_SRC_SRE;
	int ret = hal_irq_attach(VIC_TPU_INT1_IRQ, on_mid, NULL);

	if (ret < 0)
		return ret;
	return hal_irq_set_prio(VIC_TPU_INT1_IRQ, priority);
}

void hal_tpu_mid_irq_tick(uint32_t tick) {
	TPU_INT(1) = tick;
}

void hal_tpu_mid_irq_enable(bool enable) {
	if (enable)
		hal_irq_enable(VIC_TPU_INT1_IRQ);
	else
		hal_irq_disable(VIC_TPU_INT1_IRQ);
}
