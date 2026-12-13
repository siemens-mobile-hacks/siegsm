/* SPDX-License-Identifier: MIT */
/*
 * hal/tpu: the counter set-up (doc/hw/gsm-l1.md facts 1-3) and the event and telegram word
 * layouts the emulator and the bsp's layer 1 use (facts 4, 6, 7).
 */
#include <pmb887x.h>

#include <hal/tpu.h>

#include "../tap.h"

static const struct hal_tpu_event WINDOW[] = {
        {HAL_TPU_SET, 0, 0x0001, HAL_TPU_DEC(HAL_TPU_FRAME)},
        {HAL_TPU_SET, 10, 0x003C, HAL_TPU_RF(3)},
        {HAL_TPU_CLEAR, 10, 0x075A, HAL_TPU_DEC(HAL_TPU_RX_CLEAR) | HAL_TPU_RF(13) | HAL_TPU_TOUT(2)},
};

HALTEST_SUITE(tpu) {
	hal_tpu_init(HAL_TPU_FRAME_TICKS);
	tap_eq_u32("module clock on, RMC 1", 0x100, TPU_CLC & 0xFF00);
	tap_eq_u32("GSMCLK1: K = 1", 1, TPU_GSMCLK1);
	tap_eq_u32("GSMCLK2: L = 4", 4, TPU_GSMCLK2);
	tap_eq_u32("OVERFLOW: 9999 ticks a frame", 9999, TPU_OVERFLOW);
	tap_eq_u32("OFFSET 0", 0, TPU_OFFSET);
	tap_eq_u32("INT0 at tick 0", 0, TPU_INT(0));
	tap_eq_u32("SRC0: interrupt enable (the clear bit is write-only)", MOD_SRC_SRE, TPU_SRC(0));
	tap_eq_u32("RFCON1: strobe active high", TPU_RFCON1_STBSEL_ACTIVE_HIGH, TPU_RFCON1);
	tap_eq_u32("RFCON2 0", 0, TPU_RFCON2);
	tap_eq_u32("counter stopped", 0, TPU_PARAM);

	/*
	 * A published window is double-buffered: EAPB, EAPT and TGER take effect at the next frame
	 * start (fact 6), so only the written words can be read back here. The stock's SCH window
	 * shape: the words as the bsp writes them (fact 4).
	 */
	hal_tpu_publish(0, WINDOW, 3, 0x8000C003u);
	tap_eq_u32("SET group 0: the trigger bits above 16", 0x4000, TPU_RAM(512));
	tap_eq_u32("  tick", 0x0001, TPU_RAM(513));
	tap_eq_u32("  decoder 15 in bits 10:6", 15u << 6, TPU_RAM(514));
	tap_eq_u32("SET group 10, trigger 8 + 3 in bits 5:0", 0x4000 | 10u << 9, TPU_RAM(515));
	tap_eq_u32("  tick", 0x003C, TPU_RAM(516));
	tap_eq_u32("  trigger bits 15:0", 11u, TPU_RAM(517));
	/* CLEAR group 10: decoder 5, slot 13 and T_OUT2 in one word pair. */
	uint32_t trig = HAL_TPU_DEC(HAL_TPU_RX_CLEAR) | HAL_TPU_RF(13) | HAL_TPU_TOUT(2);
	tap_eq_u32("CLEAR group 10 with T_OUT2 above bit 16", 0x8000 | 10u << 9 | (trig >> 16), TPU_RAM(518));
	tap_eq_u32("  tick without trigger bit 25", 0x075A, TPU_RAM(519));
	tap_eq_u32("  decoder, slot and the low T_OUT bits", trig & 0xFFFFu, TPU_RAM(520));

	hal_tpu_publish(1, WINDOW, 3, 0x8000C003u);
	/* A telegram trigger of bank 1 names a slot 20 higher (fact 7). */
	tap_eq_u32("bank 1's window starts at 0xFF", 0x4000, TPU_RAM(512 + HAL_TPU_BANK1_FIRST));
	tap_eq_u32("bank 1 moves slot 3 to trigger 31", 0x4000 | 10u << 9, TPU_RAM(512 + HAL_TPU_BANK1_FIRST + 3));
	tap_eq_u32("  trigger bits 15:0", 31u, TPU_RAM(512 + HAL_TPU_BANK1_FIRST + 5));
	hal_tpu_publish(0, WINDOW, 0, 0);
	tap_eq_u32("an empty window is allowed", 0, TPU_EAPB);

	/* Telegram slots (fact 7): control, then the bytes MSB first. */
	hal_tpu_slot(0, 5, 0x123456, 3);
	tap_eq_u32("slot control: 3 bytes (bits 5:4 = 2), MSB first, strobe 0", 0x0320, TPU_RAM(64 + 5 * 4));
	tap_eq_u32("byte 2", 0x12, TPU_RAM(64 + 5 * 4 + 1));
	tap_eq_u32("byte 1", 0x34, TPU_RAM(64 + 5 * 4 + 2));
	tap_eq_u32("byte 0", 0x56, TPU_RAM(64 + 5 * 4 + 3));
	hal_tpu_slot(1, 19, 0xABCD, 2);
	tap_eq_u32("bank 1's last slot: 2 bytes", 0x0310, TPU_RAM(64 + 39 * 4));
	tap_eq_u32("  data", 0xAB, TPU_RAM(64 + 39 * 4 + 1));
	tap_eq_u32("  data", 0xCD, TPU_RAM(64 + 39 * 4 + 2));
	hal_tpu_slot_disable(1, 0);
	tap_eq_u32("a disabled slot sends R4 = 0", 0x0300, TPU_RAM(64 + 20 * 4));
	tap_eq_u32("  telegram 0x04", 0x04, TPU_RAM(64 + 20 * 4 + 1));

	/* The ramp RAM as the stock writes slot 0's (doc/hw/gsm-l1-calibration.md fact 36): a zero,
	 * 16 rising values, two zeros, 16 falling values, a zero, from TPU RAM 0x380 (word 224). */
	uint16_t up[HAL_TPU_RAMP_STEPS], down[HAL_TPU_RAMP_STEPS];

	for (unsigned int i = 0; i < HAL_TPU_RAMP_STEPS; i++) {
		up[i] = (uint16_t)(0x100 + i);
		down[i] = (uint16_t)(0x200 + i);
	}
	hal_tpu_ramp(up, down);
	tap_eq_u32("ramp: a zero at 0x380", 0, TPU_RAM(224));
	tap_eq_u32("  the first rising value at 0x384", 0x100, TPU_RAM(225));
	tap_eq_u32("  the top at 0x3C0", 0x10F, TPU_RAM(240));
	tap_eq_u32("  zeros at 0x3C4 and 0x3C8", 0, TPU_RAM(241) | TPU_RAM(242));
	tap_eq_u32("  the first falling value at 0x3CC", 0x200, TPU_RAM(243));
	tap_eq_u32("  the last at 0x408", 0x20F, TPU_RAM(258));
	tap_eq_u32("  a zero at 0x40C", 0, TPU_RAM(259));
	hal_tpu_init(HAL_TPU_FRAME_TICKS);
}
