/* SPDX-License-Identifier: MIT */
/*
 * The SGOLD2's and the SGOLD's radio hardware as layer 1 (platform/gsm-l1) uses it: the TPU, the RF transceiver,
 * the AFC, the DSP and its shared memory, the calibration in the phone's EEPROM partitions, a
 * few board facts, sensors and the CPU clock. The host firmware implements every function
 * (doc/api.md, section 4.4). The functions mirror register-level drivers one to one: same
 * arguments, same units. "fact N" refers to the hardware write-ups the drivers were made from
 * (FW89 doc/hw/gsm-l1*.md).
 *
 * Functions marked "interrupt" are called from the TPU interrupts; the others from threads.
 * Functions return 0 or a negative errno where they can fail.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*l1hw_irq_handler_t)(int irq, void *arg);

/* ---- TPU --------------------------------------------------------------------------------------- */
#define L1HW_TPU_FRAME_TICKS 10000u
#define L1HW_TPU_BANKS       2u
/* Bank 1's first event, in words after bank 0's, and the most events that fit per bank. */
#define L1HW_TPU_BANK1_FIRST 0xFFu
#define L1HW_TPU_MAX_EVENTS  85u
/* RF control RAM: 20 telegram slots per bank; a trigger 8 + slot (bank 0) or 28 + slot (bank 1)
 * sends one. */
#define L1HW_TPU_RF_SLOTS 20u

/* Event operations (gsm-l1.md fact 4). */
enum l1hw_tpu_op {
	L1HW_TPU_REPLACE = 0x0000,
	L1HW_TPU_SET = 0x4000,
	L1HW_TPU_CLEAR = 0x8000,
	/* The event's tick is a signed offset added to the following events' ticks. */
	L1HW_TPU_ADVANCE = 0xC000,
};

/* Decoder codes in trigger bits 10:6 (fact 5). */
enum l1hw_tpu_decoder {
	L1HW_TPU_EQON = 1,
	L1HW_TPU_MONON = 2,
	L1HW_TPU_SCON = 3,
	L1HW_TPU_FCON = 4,
	L1HW_TPU_RX_CLEAR = 5, /* clears EQON, MONON, SCON and FCON */
	L1HW_TPU_RXON = 6,
	L1HW_TPU_RXOFF = 7,
	L1HW_TPU_TXON = 8,
	L1HW_TPU_TXOFF = 9,
	L1HW_TPU_GP0 = 10,
	L1HW_TPU_GP1 = 11,
	L1HW_TPU_GP2 = 12,
	L1HW_TPU_GP3 = 13,
	L1HW_TPU_GP4 = 14,
	L1HW_TPU_FRAME = 15,
	L1HW_TPU_SYSMCU = 16,
	L1HW_TPU_CODON = 17,
	L1HW_TPU_CODON_OFF = 18,
};

struct l1hw_tpu_event {
	uint16_t op;
	uint8_t group;
	uint16_t tick;
	uint32_t triggers;
};

/* Trigger bits of an event: a decoder code, a telegram slot of the bank being published, the ADC
 * trigger and the T_OUT pins. */
#define L1HW_TPU_DEC(d)  ((uint32_t)(d) << 6)
#define L1HW_TPU_RF(s)   ((uint32_t)(s) + 8u)
#define L1HW_TPU_ADC     (1u << 11)
#define L1HW_TPU_TOUT(n) (1u << (12 + (n)))

/* Group enable bits for l1hw_tpu_publish(), one per event group; group 31 closes every window. */
#define L1HW_TPU_GROUP(g) (1u << (g))

/*
 * Clock and counter: CLC on, K = 1 and L = 4 (2.1667 MHz, 10 000 ticks a frame at fSYS 52 MHz),
 * OVERFLOW = ticks - 1, OFFSET 0, INT0 at tick 0, RFCON1 strobe active high, RFCON2 0, and both
 * RAMs cleared (facts 1-3, 7, 9). The counter is stopped until l1hw_tpu_start().
 */
void l1hw_tpu_init(uint32_t ticks);
/* PARAM = TINI|FDIS: the counter runs (fact 2). Until then a published window is held. */
void l1hw_tpu_start(void);
/* PARAM = 0 and the frame interrupt off: nothing runs. */
void l1hw_tpu_stop(void);

/*
 * Writes events into the bank and publishes it for the next frame: the window is events[0..n) and
 * only the groups in groups run (fact 6). n <= L1HW_TPU_MAX_EVENTS. Telegram triggers 8..27 of
 * bank 1 name slots 20..39. Safe in interrupt context.
 */
void l1hw_tpu_publish(unsigned int bank, const struct l1hw_tpu_event *events, size_t n,
        uint32_t groups);
/*
 * RF control RAM: slot of a bank holds a telegram of 1-3 bytes, MSB first, strobe 0
 * (gsm-l1-rf.md fact 9): a telegram is register address | value << 3 (fact 5).
 */
void l1hw_tpu_slot(unsigned int bank, unsigned int slot, uint32_t telegram, unsigned int bytes);
/* A slot that sends only R4 = 0, the end-of-receive telegram (gsm-l1-rf.md fact 9). */
void l1hw_tpu_slot_disable(unsigned int bank, unsigned int slot);

/*
 * The power ramp of the first uplink timeslot in the ramp RAM after the telegram slots (TPU RAM
 * 0x380, doc/hw/gsm-l1-calibration.md fact 36): 16 rising APC DAC values, sent by RF trigger 48 at
 * the burst start, and 16 falling ones, trigger 49 at its end, each run framed by zero words as the
 * stock writes them. Both banks share it. Safe in interrupt context.
 */
#define L1HW_TPU_RAMP_STEPS 16u
void l1hw_tpu_ramp(const uint16_t up[L1HW_TPU_RAMP_STEPS], const uint16_t down[L1HW_TPU_RAMP_STEPS]);

/* CORRECTION: the current frame ends after ticks, 1..0x7FFF, a short or a long frame (fact 8). */
void l1hw_tpu_frame_ticks(uint32_t ticks);
/* The counter, 0..ticks-1 within the current frame. */
uint16_t l1hw_tpu_counter(void);

void l1hw_tpu_late_counts(uint32_t *frame, uint32_t *mid, uint32_t *commit);
/* Both readings are zero until the first late INT1. */
void l1hw_tpu_first_late_mid(uint16_t *tick, uint16_t *scheduled);

/*
 * The frame interrupt (INT0, at the start of every frame): the handler runs with the source
 * cleared, as the stock's does (fact 10). priority is the interrupt controller's priority (8 on the PMB887x VIC).
 */
int l1hw_tpu_irq_attach(l1hw_irq_handler_t handler, void *arg, unsigned int priority);
void l1hw_tpu_irq_enable(bool enable);
/*
 * The second interrupt, INT1, at l1hw_tpu_mid_irq_tick() within every frame (0 until set): the
 * layer 1's mid-frame step, after the DSP has decoded the frame's bursts.
 */
int l1hw_tpu_mid_irq_attach(l1hw_irq_handler_t handler, void *arg, unsigned int priority);
void l1hw_tpu_mid_irq_tick(uint32_t tick);
void l1hw_tpu_mid_irq_enable(bool enable);

/* ---- RF transceiver ---------------------------------------------------------------------------- */
/* GSM900 0-124, E-GSM 975-1023, DCS1800 512-885, PCS1900 512-810 and GSM850 128-251, in this
 * order: the stock's scan order (gsm-l1.md fact 13). */
#define L1HW_RF_CHANNELS 971u

enum l1hw_rf_band {
	L1HW_RF_GSM900,
	L1HW_RF_DCS1800,
	L1HW_RF_PCS1900,
	L1HW_RF_GSM850,
	L1HW_RF_BANDS
};

/* A channel by scan index, 0..L1HW_RF_CHANNELS-1. */
struct l1hw_rf_channel {
	uint8_t band;
	uint16_t arfcn;
};
struct l1hw_rf_channel l1hw_rf_channel(unsigned int index);
/* The scan index of a channel; L1HW_RF_CHANNELS if the band or the ARFCN is not one of the four
 * bands' (the same numbers name a DCS1800 and a PCS1900 channel, so the band is needed). */
unsigned int l1hw_rf_index(uint8_t band, uint16_t arfcn);

/*
 * The transceiver the telegrams below are for (FW89: doc/hw/gsm-l1-rf-bright6pla.md): the
 * HD155153NP (the S68's HD155165BP too) or the E71's Bright 6PLA. Layer 1 takes the transmit
 * window's timing from it (gsm-l1-rf-bright6pla.md fact 12). Fixed once l1hw_rf_board_init()
 * returns.
 */
enum l1hw_rf_chip {
	L1HW_RF_HD155153NP,
	L1HW_RF_BRIGHT6PLA,
	/* The SGOLD's (doc/hw/gsm-l1-sgold.md). */
	L1HW_RF_HD155155,
	L1HW_RF_HD155165,
	L1HW_RF_PMB6270,
};
enum l1hw_rf_chip l1hw_rf_chip(void);
/* SGOLD: the phone's stock takes the number of dummy bits in front of a burst from the transceiver's driver,
 * instead of 15 (hex) for all (FW89's doc/hw/gsm-l1-sgold.md, "The dummy bits"). */
bool l1hw_rf_dummy_by_driver(void);
/* The Bright's crystal sub-range (R7 bits 19:14) the next init telegrams carry: layer 1 calls it
 * after l1hw_rf_board_init() (which starts from the phone's EEFULL 5436). Not used otherwise. */
void l1hw_rf_subrange_set(uint8_t subrange);

/* R1's MODE field (bits 20:19): the stock's receive windows use 0 and its monitors 3. */
#define L1HW_RF_MODE_RX 0u
#define L1HW_RF_MODE_MONITOR 3u

/* Telegrams, as l1hw_tpu_slot() takes them: value << 3 | register address on the HD155153NP,
 * register << 20 | value on the Bright. */
/* R1 for receiving a channel: band, divider, RECEIVE and the stock's TX_OFFSET ranges (fact 6). */
uint32_t l1hw_rf_receive(uint8_t band, uint16_t arfcn, unsigned int mode);
/*
 * R1 for transmitting on it: RECEIVE clear and the synthesiser at the uplink frequency + 80 MHz,
 * or + 82 MHz where the receive telegram sets TX_OFFSET (facts 6, 7: DCS 512 = 0x008BDE, DCS 700
 * = 0x048EF6, GSM900 30 = 0x09881).
 */
uint32_t l1hw_rf_transmit(uint8_t band, uint16_t arfcn);
/* SGOLD only: the telegram that goes out after the channel's, three bytes; the HD155165 has none (0). */
uint32_t l1hw_rf_second(uint8_t band, uint16_t arfcn, bool transmit);

/* R3 as the stock sends it 170 us after the transmit R1 (T-EL71-IDLE 8.0924 s, 8.4109 s): the
 * register's meaning is unknown, the value is 0x3F81 on every transmit seen; the S68 sends 0x00
 * (one byte). The byte count is l1hw_rf_transmit_aux_bytes(). */
uint32_t l1hw_rf_transmit_aux(void);
unsigned int l1hw_rf_transmit_aux_bytes(void);
/* R4 = 0 (one byte), the end of every window: what l1hw_tpu_slot_disable() sends. */
uint32_t l1hw_rf_end(void);
/* The Bright's R6 = 0 (one byte) before the transmit's R4; the HD155153NP's l1hw_rf_end(). */
uint32_t l1hw_rf_transmit_end(void);

/*
 * Gain state (fact 11): bits 15:8 a signed residual (dB x 8), bits 7:6 the front-end range, bits
 * 5:0 the PGA step. L1HW_RF_GAIN_INITIAL is the stock's start-up gain: range 1, step 15; on the
 * S68 range 2, step 22 (R2 0x16, board-s68.md fact 76).
 */
#define L1HW_RF_GAIN(range, step) ((uint16_t)(((range) << 6) | (step)))
uint16_t l1hw_rf_gain_initial(void);
#define L1HW_RF_GAIN_INITIAL l1hw_rf_gain_initial()
/* The monitor level (quarter dB) of the emulator's cell, -60 dBm, at L1HW_RF_GAIN_INITIAL: 48 on
 * the EL71 and S75, 207 on the S68 (gsm-l1-rf.md fact 14; board-s68.md fact 76), 103 on the
 * E71's Bright 6PLA (FW89: gsm-l1-rf-bright6pla.md fact 22). Provisional until the calibration
 * blocks are read. */
int16_t l1hw_rf_level_ref(void);
/* Whose uplink window the phone's stock uses (FW89: doc/hw/gsm-l1.md fact 28), or
 * board-s68.md for the HD155165BP. */
enum l1hw_rf_tx_layout {
	L1HW_RF_TX_EL71,
	L1HW_RF_TX_S75,
	L1HW_RF_TX_E71,
	L1HW_RF_TX_S68, /* HD155165BP, PF08143B */
};
enum l1hw_rf_tx_layout l1hw_rf_tx_layout(void);
#define L1HW_RF_GAIN_RANGE(g) (((g) >> 6) & 3u)
#define L1HW_RF_GAIN_STEP(g)  ((g) & 0x3Fu)
/* R2: FRONT_END from the range (0 -> 3, 1 -> 2, 2 -> 0) and the PGA step; two bytes. */
uint32_t l1hw_rf_gain(uint8_t band, uint16_t gain); /* the SGOLD's Hitachi chips need the band */
/* SGOLD only: its bytes, and its state's bits are l1_agc_cal.c's (platform/gsm-l1/sgold). */
unsigned int l1hw_rf_gain_bytes(void);
/* The gain telegram of a raw HD155153NP R2 value: bits 5:0 PGA step, bits 7:6 front end (fact 5);
 * the Bright's of the same front end and step. */
uint32_t l1hw_rf_gain_r2(uint8_t r2);

/* The RF init telegrams of gsm-l1-rf.md fact 8: R1 = 0, R5 = 0x000008, R6 sub-registers 0, 1, 2,
 * then 4-7 with the AM loop's calibration (l1hw_rf_am_loop()), then R7 = 0 (one byte): ten, the
 * stock's. Without the calibration R6 sub-register 4 goes without it and 5-7 not at all: seven. The
 * S68's are eight (board-s68.md fact 74), the Bright's nineteen (gsm-l1-rf-bright6pla.md fact 8).
 * L1HW_RF_INIT_TELEGRAMS is the most there are. gap: spacings the init window leaves before the
 * telegram (the Bright's fifth: three); again: what the init windows after the radio's first
 * send in its place (the Bright's R4 and R7: R0 = 0; otherwise the telegram). */
#define L1HW_RF_INIT_TELEGRAMS 19u
struct l1hw_rf_init_telegram {
	uint32_t telegram;
	unsigned int bytes;
	unsigned int gap;
	uint32_t again;
};
/* The AM loop's four (a, b) pairs of EELITE 27 (gsm-l1-rf.md fact 25), or NULL: none. R6
 * sub-registers 5, 6, 7 and 4 carry pairs 0-3 in telegram bits 16:11 (a) and 19:17 (b). Not on the S68. */
#define L1HW_RF_AM_LOOP_PAIRS 4u
void l1hw_rf_am_loop(const uint16_t pairs[L1HW_RF_AM_LOOP_PAIRS][2]);
/* Fills slots[0..n) in the stock's order and returns n. */
unsigned int l1hw_rf_init_telegrams(struct l1hw_rf_init_telegram slots[L1HW_RF_INIT_TELEGRAMS]);

/*
 * The radio's pins and rails (facts 1-3): T_OUT2, T_OUT3, T_OUT8 and RF_STR0 to the TPU, PM_RF2_EN
 * high, then the stock's supply writes RF_VOLTAGE 0x12, RF_ENABLE 0x01, RF_VOLTAGE 0x1A,
 * RF_ENABLE 0x03 (VRF1, then VRF2, at 2.85 V; VRF3's level 1 as the stock sets it). Returns 0 or a
 * negative errno.
 */
int l1hw_rf_board_init(void);
void l1hw_rf_board_stop(void);
/*
 * The receiver's supply between two paging blocks and while no channel is worked, from the frame
 * interrupts: false: this phone keeps it on (its stock does), and nothing has changed. Switched
 * on, the transceiver needs a frame before its init telegrams.
 */
bool l1hw_rf_board_power(bool on);

/* ---- AFC --------------------------------------------------------------------------------------- */
/* The stock's value before its AFC loop runs (gsm-l1-dsp.md fact 18). */
#define L1HW_AFC_START 0x4800u

/* Module clock on. */
void l1hw_afc_init(void);
/* value is 0..0x7FFF; the output is driven while enable is set. */
void l1hw_afc_set(uint16_t value, bool enable);

/* ---- DSP ------------------------------------------------------------------------------------ */

/* The shared memory, in 16-bit words from its start. Interrupt and thread. */
uint16_t l1hw_dsp_shared_get(unsigned int word);
void l1hw_dsp_shared_set(unsigned int word, uint16_t value);
void l1hw_dsp_shared_read(unsigned int word, uint16_t *dst, size_t n);
void l1hw_dsp_shared_fill(unsigned int word, uint16_t value, size_t n);
/* The ARM-to-DSP communication flags. Interrupt and thread. */
void l1hw_dsp_flags_set(uint16_t flags);
void l1hw_dsp_flags_clear(uint16_t flags);
uint16_t l1hw_dsp_flags(void);

/*
 * The DSP service. The host owns the DSP (it boots it and shares it with its audio, speech and
 * decoder users) and gives layer 1 three command pipes:
 *   RESERVED  layer 1's own: the frame interrupt's commands and the set-up;
 *   CONFIG    threads only: configuration commands;
 *   PCM       the speech path's configuration and layer 1's cipher key (from the interrupt).
 */
enum l1hw_dsp_pipe {
	L1HW_DSP_PIPE_RESERVED = 0,
	L1HW_DSP_PIPE_CONFIG = 1,
	L1HW_DSP_PIPE_PCM = 2,
};
/* Boots the DSP if nobody did yet: 0 or a negative errno. Thread. */
int l1hw_dsp_init(void);
/* A command and its wait for the answer: the answer's status, or a negative errno. Thread. */
int l1hw_dsp_command(enum l1hw_dsp_pipe pipe, uint16_t id, const uint16_t *params, size_t n);
/*
 * A command from the interrupt, without waiting: send writes it and pulses the DSP's interrupt
 * (-EBUSY while the pipe's slot is taken), pending tells whether it is still unanswered, reply
 * reads the answer. Interrupt.
 */
int l1hw_dsp_irq_send(enum l1hw_dsp_pipe pipe, uint16_t id, const uint16_t *params, size_t n);
bool l1hw_dsp_irq_pending(enum l1hw_dsp_pipe pipe);
int l1hw_dsp_irq_reply(enum l1hw_dsp_pipe pipe);
/* Keeps the DSP powered while layer 1 runs: 0, or -ENODEV before l1hw_dsp_init(). Thread. */
int l1hw_dsp_power_hold(void);
void l1hw_dsp_power_release(void);
/* Nobody but layer 1 uses the DSP: an IDLE from the interrupt stops no sound. Interrupt. */
bool l1hw_dsp_idle_ok(void);
/* Whether layer 1 leaves the DSP alone until its next command: the DSP's clock may stop meanwhile. Every
 * frame on a chip with L1_DSP_RESTS, interrupt. True while it is stopped. */
bool l1hw_dsp_rest(bool rest);
/* The DSP has stopped answering: what the transmitter would send now is unknown. Any context. */
bool l1hw_dsp_hung(void);
/* The XRAM a traffic channel borrows from the host's other DSP users. Thread and interrupt. */
void l1hw_dsp_xram_claim(void);
void l1hw_dsp_xram_release(void);
/* The staging words the packet channel writes: claimed while layer 1 owns them; busy while a
 * command of another user still reads them. Interrupt and thread. */
void l1hw_dsp_staging_claim(void);
void l1hw_dsp_staging_release(void);
bool l1hw_dsp_staging_busy(void);

/* ---- Calibration ---------------------------------------------------------------------------- */

#define L1HW_CAL_INLINE_MAX 16u

/* A block of the EELITE partition: data points into the partition, or at inline_data for the
 * small blocks the partition's index holds itself. */
struct l1hw_cal_block {
	const uint8_t *data;
	uint32_t size;
	uint8_t version;
	uint8_t inline_data[L1HW_CAL_INLINE_MAX];
};
/* 0, -ENOENT (no partition, no such block), -EINVAL (a damaged index) or another errno; -EAGAIN when
 * the flash was busy and the block may be there: layer 1 looks again at its next use. Thread; may
 * wait for a write of the flash, so what writes it never waits for layer 1. */
int l1hw_cal_eelite(uint32_t id, struct l1hw_cal_block *block);
/* An EEFULL block copied into buf (at most max bytes): its length and version. The result as
 * l1hw_cal_eelite()'s. Thread. */
int l1hw_cal_eefull(uint32_t id, uint8_t *buf, uint32_t max, uint32_t *len, uint8_t *version);
/*
 * Writes len bytes at offset of EEFULL block id's data (after its version byte) the stock's way: a
 * new copy of the whole block, the old one marked obsolete, read back and checked. Layer 1 writes
 * only two fields: the Bright 6PLA's sub-range, block 5436 at 0x12, 2 bytes, and the AFC learning's
 * sums, block 5439 at 0x34, 16 bytes. EEFULL is otherwise never written. 0, or a negative errno
 * (-ENOENT no such block, -ENOSPC no room without the stock's clean-up, -EINVAL a layout the port
 * doesn't know, -EIO the flash). Thread, never from an interrupt; may take milliseconds.
 */
int l1hw_cal_eefull_write(uint32_t id, uint32_t offset, const uint8_t *data, uint32_t len);

/* ---- Board ---------------------------------------------------------------------------------- */

/* The receive gain control runs on this board. */
bool l1hw_agc_enabled(void);
/* The external antenna detector reads "connected" (false where the board has none). */
bool l1hw_antenna_detect(void);
/* The open/close switches select the second transmit calibration set (gsm-l1-calibration.md
 * fact 35; false where the board has none). */
bool l1hw_tx_second_set(void);

/* ---- Sensors, clocks ------------------------------------------------------------------------ */

/* The battery voltage in mV: 0 or a negative errno. Thread. */
int l1hw_battery_mv(int *mv);
/* The board temperature in 0.1 K: 0, or -ENOENT with l1hw_temperature_status() saying why, or
 * another negative errno. Thread. */
int l1hw_temperature_dk(int *dk);
enum l1hw_temperature_status {
	L1HW_TEMP_OK,
	L1HW_TEMP_NO_CALIBRATION,
	L1HW_TEMP_NO_TABLE,
};
enum l1hw_temperature_status l1hw_temperature_status(void);

/* The CPU clock each of layer 1's users needs at least; L1HW_CPU_LOW drops the request. Any
 * thread, and the interrupt. */
enum l1hw_cpu_level {
	L1HW_CPU_LOW,   /* 6.5 MHz on the PMB887x */
	L1HW_CPU_52M,
	L1HW_CPU_104M,
};
enum l1hw_cpu_client {
	L1HW_CPU_L1,    /* the scheduler while a frame's work is due */
	L1HW_CPU_RADIO, /* a dedicated or packet channel */
	L1HW_CPU_SIM,   /* the SIM exchange */
};
void l1hw_cpu_request(enum l1hw_cpu_client client, enum l1hw_cpu_level level);
/* The platform's deep sleep, with layer 1 as its client (gsm_l1_sleep_frames() and
 * gsm_l1_slept(), siegsm/gsm_l1.h): given when the scheduler starts, NULLs when it stops. Thread. */
void l1hw_sleep_client(uint32_t (*frames)(void), void (*slept)(uint32_t frames));
/* The mixed-signal domain's clock: the PLL (104 MHz, which the modulator's symbol rate needs)
 * or the oscillator (26 MHz), as layer 1 needs it. A host whose audio shares the domain may tie the
 * PLL to the DSP's power instead and ignore this. Thread. */
void l1hw_clock_ms_pll(bool on);

#ifdef __cplusplus
}
#endif
