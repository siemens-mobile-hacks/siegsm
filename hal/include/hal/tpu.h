/* SPDX-License-Identifier: MIT */
/*
 * The TPU as layer 1 runs it (doc/hw/gsm-l1.md): a counter of HAL_TPU_FRAME_TICKS per TDMA frame,
 * an interrupt at every frame start, and two banks of timed events in the timer RAM, published one
 * frame ahead and run in turns. Events strobe RF telegrams from the RF control RAM, switch T_OUT
 * pins and raise the DSP's decoder signals. One user: platform/gsm-l1 (and the HAL tests).
 *
 * Functions return 0 or a negative errno where they can fail.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <hal/os.h>

#define HAL_TPU_FRAME_TICKS 10000u
#define HAL_TPU_BANKS       2u
/* Bank 1's first event, in words after bank 0's, and the most events that fit per bank. */
#define HAL_TPU_BANK1_FIRST 0xFFu
#define HAL_TPU_MAX_EVENTS  85u
/* RF control RAM: 20 telegram slots per bank; a trigger 8 + slot (bank 0) or 28 + slot (bank 1)
 * sends one. */
#define HAL_TPU_RF_SLOTS 20u

/* Event operations (gsm-l1.md fact 4). */
enum hal_tpu_op {
	HAL_TPU_REPLACE = 0x0000,
	HAL_TPU_SET = 0x4000,
	HAL_TPU_CLEAR = 0x8000,
	/* The event's tick is a signed offset added to the following events' ticks. */
	HAL_TPU_ADVANCE = 0xC000,
};

/* Decoder codes in trigger bits 10:6 (fact 5). */
enum hal_tpu_decoder {
	HAL_TPU_EQON = 1,
	HAL_TPU_MONON = 2,
	HAL_TPU_SCON = 3,
	HAL_TPU_FCON = 4,
	HAL_TPU_RX_CLEAR = 5, /* clears EQON, MONON, SCON and FCON */
	HAL_TPU_RXON = 6,
	HAL_TPU_RXOFF = 7,
	HAL_TPU_TXON = 8,
	HAL_TPU_TXOFF = 9,
	HAL_TPU_GP0 = 10,
	HAL_TPU_GP1 = 11,
	HAL_TPU_GP2 = 12,
	HAL_TPU_GP3 = 13,
	HAL_TPU_GP4 = 14,
	HAL_TPU_FRAME = 15,
	HAL_TPU_SYSMCU = 16,
	HAL_TPU_CODON = 17,
	HAL_TPU_CODON_OFF = 18,
};

struct hal_tpu_event {
	uint16_t op;
	uint8_t group;
	uint16_t tick;
	uint32_t triggers;
};

/* Trigger bits of an event: a decoder code, a telegram slot of the bank being published, the ADC
 * trigger and the T_OUT pins. */
#define HAL_TPU_DEC(d)  ((uint32_t)(d) << 6)
#define HAL_TPU_RF(s)   ((uint32_t)(s) + 8u)
#define HAL_TPU_ADC     (1u << 11)
#define HAL_TPU_TOUT(n) (1u << (12 + (n)))

/* Group enable bits for hal_tpu_publish(), one per event group; group 31 closes every window. */
#define HAL_TPU_GROUP(g) (1u << (g))

/*
 * Clock and counter: CLC on, K = 1 and L = 4 (2.1667 MHz, 10 000 ticks a frame at fSYS 52 MHz),
 * OVERFLOW = ticks - 1, OFFSET 0, INT0 at tick 0, RFCON1 strobe active high, RFCON2 0, and both
 * RAMs cleared (facts 1-3, 7, 9). The counter is stopped until hal_tpu_start().
 */
void hal_tpu_init(uint32_t ticks);
/* PARAM = TINI|FDIS: the counter runs (fact 2). Until then a published window is held. */
void hal_tpu_start(void);
/* PARAM = 0 and the frame interrupt off: nothing runs. */
void hal_tpu_stop(void);

/*
 * Writes events into the bank and publishes it for the next frame: the window is events[0..n) and
 * only the groups in groups run (fact 6). n <= HAL_TPU_MAX_EVENTS. Telegram triggers 8..27 of
 * bank 1 name slots 20..39. Safe in interrupt context.
 */
void hal_tpu_publish(unsigned int bank, const struct hal_tpu_event *events, size_t n,
        uint32_t groups);
/*
 * RF control RAM: slot of a bank holds a telegram of 1-3 bytes, MSB first, strobe 0
 * (gsm-l1-rf.md fact 9): a telegram is register address | value << 3 (fact 5).
 */
void hal_tpu_slot(unsigned int bank, unsigned int slot, uint32_t telegram, unsigned int bytes);
/* A slot that sends only R4 = 0, the end-of-receive telegram (gsm-l1-rf.md fact 9). */
void hal_tpu_slot_disable(unsigned int bank, unsigned int slot);

/*
 * The power ramp of the first uplink timeslot in the ramp RAM after the telegram slots (TPU RAM
 * 0x380, doc/hw/gsm-l1-calibration.md fact 36): 16 rising APC DAC values, sent by RF trigger 48 at
 * the burst start, and 16 falling ones, trigger 49 at its end, each run framed by zero words as the
 * stock writes them. Both banks share it. Safe in interrupt context.
 */
#define HAL_TPU_RAMP_STEPS 16u
void hal_tpu_ramp(const uint16_t up[HAL_TPU_RAMP_STEPS], const uint16_t down[HAL_TPU_RAMP_STEPS]);

/* CORRECTION: the current frame ends after ticks, 1..0x7FFF, a short or a long frame (fact 8). */
void hal_tpu_frame_ticks(uint32_t ticks);
/* The counter, 0..ticks-1 within the current frame. */
uint16_t hal_tpu_counter(void);

/* Stock timing limits (gsm-l1-dsp.md fact 49). */
static inline bool hal_tpu_frame_late(uint32_t tick) {
	return tick > 2166u;
}

static inline bool hal_tpu_mid_late(uint32_t tick, uint32_t scheduled) {
	return tick < scheduled || tick > scheduled + 900u;
}

static inline bool hal_tpu_commit_late(uint32_t tick, uint32_t overflow) {
	return tick + 100u > overflow;
}

void hal_tpu_late_counts(uint32_t *frame, uint32_t *mid, uint32_t *commit);
/* Both readings are zero until the first late INT1. */
void hal_tpu_first_late_mid(uint16_t *tick, uint16_t *scheduled);

/*
 * The frame interrupt (INT0, at the start of every frame): the handler runs with the source
 * cleared, as the stock's does (fact 10). priority is a VIC priority (hal/vic.h).
 */
int hal_tpu_irq_attach(hal_irq_handler_t handler, void *arg, unsigned int priority);
void hal_tpu_irq_enable(bool enable);
/*
 * The second interrupt, INT1, at hal_tpu_mid_irq_tick() within every frame (0 until set): the
 * layer 1's mid-frame step, after the DSP has decoded the frame's bursts.
 */
int hal_tpu_mid_irq_attach(hal_irq_handler_t handler, void *arg, unsigned int priority);
void hal_tpu_mid_irq_tick(uint32_t tick);
void hal_tpu_mid_irq_enable(bool enable);
