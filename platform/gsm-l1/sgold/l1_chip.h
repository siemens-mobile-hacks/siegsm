/* SPDX-License-Identifier: MIT */
/*
 * What layer 1 needs to know of the SGOLD and its transceivers: the words of the DSP's shared
 * memory, the telegram slots, the pipe of the cipher key (doc/hw/gsm-l1-sgold.md). The SGOLD2's file
 * of the same name is in ../sgold2; a build has one of the two directories in its include path.
 */
#pragma once

#define L1_CIPHER_PIPE L1HW_DSP_PIPE_RESERVED
#define L1_DEC_PROFILE_3_0 0x1164, 0x1164, 0x12B4, 0x1164
#define L1_DEC_PROFILE_3_1 0x1164
#define L1_MODU_SENT    7u /* MODU_INIT's parameters */

#define L1_W_FCCH_RESULT  0x59u /* status, start, quality, rms, frequency */
#define L1_W_SCH_POSITION 0x63u
#define L1_W_BLOCK_FREQ   0x88u /* channel 0's frequency estimate, taken with (v & 0x3FFF) + 0x4000 */
#define L1_W_SCH_RESULT   0x68u /* metric, status, data low, data high */
#define L1_W_FRAME_STATUS 0xA8u /* the monitor's first slot, taken with bit 15 */
#define L1_W_MON_INDEX    0xA7u
#define L1_W_MON_VALUES   0xA8u
#define L1_W_RACH         0xB0u /* type, sync, reserved, ra, bsic */
#define L1_W_UL_BLOCK     0xB5u /* 23 bytes, little-endian, in 12 words */
#define L1_W_DL_STATUS    0xC2u
#define L1_W_DL_BLOCK     0xC3u
#define L1_W_TCH_UL_GO    0x103u
#define L1_W_TCH_UL_FACCH 0x104u
#define L1_W_TCH_UL_SACCH 0x110u
#define L1_W_TCH_FACCH_PRESENT 0x128u
#define L1_W_TCH_DL_FACCH 0x12Au
#define L1_W_TCH_DL_SACCH 0x138u
#define L1_W_SPEECH_ERRORS 0x16Fu

/* Channel 0's record of the last burst; its frequency is L1_W_BLOCK_FREQ. */
#define L1_W_BURST_KIND    0x7Fu
#define L1_W_BURST_LEVEL   0x82u
#define L1_W_BURST_TIMING  0x84u
#define L1_W_BURST_QUALITY 0x87u
#define L1_W_DTX_SKIP      0x171u
#define L1_W_DTX_USED      0x172u

/* The packet channel; its words share the traffic channel's. */
#define L1_W_PDCH_START   0x107u
#define L1_W_PDCH_RX      0x103u
#define L1_W_PTCCH        0x10Du
#define L1_W_PDCH_UL      0x12Au
#define L1_W_PDCH_UL_ON   0x212u
#define L1_W_PDCH_DL      0x19Au
#define L1_PDCH_UL_WORDS  0x1Cu

/* Telegram slots of a bank (20). A window has a channel telegram, most chips a second one, and a gain. */
#define L1_SLOT_RX_CHANNEL  0u
#define L1_SLOT_RX_SECOND   1u
#define L1_SLOT_RX_GAIN     2u
#define L1_SLOT_MON_CHANNEL 3u
#define L1_SLOT_MON_SECOND  4u
#define L1_SLOT_MON_GAIN    5u
#define L1_SLOT_TX_CHANNEL  6u
#define L1_SLOT_TX_SECOND   7u
#define L1_SLOT_TX_AUX      8u
#define L1_SLOT_NB_CHANNEL  9u /* monitors k = 0..2 */
#define L1_SLOT_NB_SECOND   12u
#define L1_SLOT_NB_GAIN     15u
#define L1_SLOT_RX_END      19u
#define L1_SLOT_RF_INIT     0u /* and the next nine */
/* The scan's fourth monitor takes the receive's slots, which no scan window uses. */
#define L1_SLOT_SCAN_CHANNEL(k) ((k) < L1_NB_PER_FRAME ? L1_SLOT_NB_CHANNEL + (k) : L1_SLOT_RX_CHANNEL)
#define L1_SLOT_SCAN_SECOND(k)  ((k) < L1_NB_PER_FRAME ? L1_SLOT_NB_SECOND + (k) : L1_SLOT_RX_SECOND)
#define L1_SLOT_SCAN_GAIN(k)    ((k) < L1_NB_PER_FRAME ? L1_SLOT_NB_GAIN + (k) : L1_SLOT_RX_GAIN)

/* The windows' values that differ between the chips (../sgold2/l1_chip.h). Only the HD155155's
 * serving monitor has a MODE. */
#define L1_NB_STROBES        0x0C7A, 0x126A, 0x185A
#define L1_SCAN_SETTLE       2u
#define L1_G_SCAN            1u
#define L1_INTERFERENCE_LAST 0x218u
#define L1_MODE_SERVING      (l1hw_rf_chip() == L1HW_RF_HD155155 ? L1HW_RF_MODE_MONITOR : L1HW_RF_MODE_RX)
#define L1_MODE_MONITOR      L1HW_RF_MODE_RX

/* The running clock's cap is lifted while the radio is on (S65 v58's trace, doc/hw/sgold-s66-clocks.md). */
#define L1_SEARCH_PREP_FLAG 0x80u
#define L1_CPU_FULL_ON_AIR 1
/* The DSP's clock may stop between the paging blocks (l1hw_dsp_rest()). */
#define L1_DSP_RESTS 1
/* A call's idle frame has no receive, no burst and no monitor, the frame before it no monitor ("Calls"). */
#define L1_IDLE_FRAME_EMPTY 1
/* How early a neighbour's idle frame starts (4458 - 15AE - 10000, S65 v58 A87AB16C). */
#define L1_IDLE_SHIFT 1946u
