/* SPDX-License-Identifier: MIT */
/*
 * What layer 1 needs to know of the SGOLD2 and its transceivers: the words of the DSP's shared
 * memory, the telegram slots, the pipe of the cipher key (doc/hw/gsm-l1*.md). The SGOLD's file of the
 * same name is in ../sgold; a build has one of the two directories in its include path.
 */
#pragma once

#define L1_CMD_RF_ADAPT 67u
#define L1_CIPHER_PIPE  L1HW_DSP_PIPE_PCM
/* DEC_INIT's words that differ between the chips: the end of profiles 3, 0 and 3, 1. */
#define L1_DEC_PROFILE_3_0 0x1026, 0x1026, 0x115E, 0x10FE
#define L1_DEC_PROFILE_3_1 0x10FE
#define L1_MODU_SENT    9u /* MODU_INIT's parameters */

/* Shared words (gsm-l1-dsp.md fact 9). */
#define L1_W_FCCH_RESULT  89u /* status, start, quality, rms, frequency */
#define L1_W_SCH_POSITION 103u
#define L1_W_BLOCK_FREQ   0x90u /* channel 0's frequency estimate, taken with (v & 0x3FFF) + 0x4000 */
#define L1_W_SCH_RESULT   112u /* metric, status, data low, data high */
#define L1_W_FRAME_STATUS 0xC0u /* the DSP's per-frame result, the monitor's first slot, taken with bit 15 */
#define L1_W_MON_INDEX    191u
#define L1_W_MON_VALUES   192u
#define L1_W_RX_REFERENCE    0x57Au
#define L1_W_RACH         0xC8u /* type, sync, reserved, ra, bsic */
#define L1_W_UL_BLOCK     0xCDu /* 23 bytes, little-endian, in 12 words */
#define L1_W_DL_STATUS    0xDAu
#define L1_W_DL_BLOCK     0xDBu /* 23 bytes, little-endian, in 12 words */
#define L1_W_TCH_UL_FACCH  0x11Du /* the uplink FACCH block, 23 bytes in 12 words; written for the DSP
                                  * by L1_W_TCH_UL_GO */
#define L1_W_TCH_UL_GO    0x11Cu /* 1: send the block in L1_W_TCH_UL_FACCH */
#define L1_W_TCH_UL_SACCH  0x129u /* the uplink SACCH block: its two header bytes, then 21, in 12 words */
#define L1_W_TCH_FACCH_PRESENT 0x141u
#define L1_W_TCH_DL_FACCH      0x143u
#define L1_W_TCH_DL_SACCH      0x151u
#define L1_W_SPEECH_ERRORS     0x188u

/* Channel 0's record of the last burst; its frequency is L1_W_BLOCK_FREQ. */
#define L1_W_BURST_KIND    0x87u
#define L1_W_BURST_LEVEL   0x8Au
#define L1_W_BURST_TIMING  0x8Cu
#define L1_W_BURST_QUALITY 0x8Fu
#define L1_W_DTX_SKIP      0x18Au
#define L1_W_DTX_USED      0x18Bu

/* The packet channel (gsm-l1-dsp.md facts 38-43). */
#define L1_W_PDCH_START   0x247u
#define L1_W_PDCH_RX      0x243u /* per channel: its timeslot of the assignment, 0xFFFF unused */
#define L1_W_PTCCH        0x24Du /* 0 and 1: the PTCCH's block is good; then its octets */
#define L1_W_PDCH_UL      0x26Au /* per channel, 0x52 words apart: the type, then the block */
#define L1_W_PDCH_UL_ON   0x56Au /* per channel: the channel's number when its uplink record is set */
#define L1_W_PDCH_DL      0x3B2u /* per channel, 0x1E words apart: bit errors, status, coding, the block */
#define L1_PDCH_UL_WORDS 0x52u

/* Telegram slots of a bank (20): the receivers, the monitors, the transmitter. */
#define L1_SLOT_RX_CHANNEL  0u /* BCCH/CCCH/SDCCH receive: R1, three bytes */
#define L1_SLOT_RX_GAIN     1u /* and R2, two bytes; FCCH and SCH use them too */
#define L1_SLOT_MON_CHANNEL 3u /* the serving cell's monitor, R1 and R2 */
#define L1_SLOT_MON_GAIN    4u
#define L1_SLOT_TX_CHANNEL  5u /* the uplink burst: R1 and R3 */
#define L1_SLOT_TX_POWER    6u /* then R3, three bytes */
#define L1_SLOT_NB_CHANNEL  7u /* monitors k = 0..2: R1 at 7 + k */
#define L1_SLOT_NB_GAIN     10u /* and R2 at 10 + k */
/* The scan's fourth monitor takes the receive's slots, which no scan window uses. */
#define L1_SLOT_SCAN_CHANNEL(k) ((k) < L1_NB_PER_FRAME ? L1_SLOT_NB_CHANNEL + (k) : L1_SLOT_RX_CHANNEL)
#define L1_SLOT_SCAN_GAIN(k)    ((k) < L1_NB_PER_FRAME ? L1_SLOT_NB_GAIN + (k) : L1_SLOT_RX_GAIN)
/* No second channel telegram (l1_radio.h). */
#define L1_SLOT_RX_SECOND      0u
#define L1_SLOT_MON_SECOND     0u
#define L1_SLOT_SCAN_SECOND(k) 0u
#define L1_SLOT_TX_R6       13u /* the Bright's R6 = 0 before the transmit's R4 */
#define L1_SLOT_TX_R4       14u /* R4 = 0 ends a receive and a transmit */
#define L1_SLOT_RX_END      14u
/* The RF init telegrams: slots 0-6, 0-7 on the S68 (gsm-l1-rf.md fact 8), 0-18 on the Bright
 * (gsm-l1-rf-bright6pla.md fact 8). */
#define L1_SLOT_RF_INIT     0u

/* The windows' values that differ between the chips: a neighbour's strobes in the camp, the group of the
 * scan's monitors, the end of the last interference measurement after its strobe, the MODE of the
 * serving cell's monitor and of the others. */
#define L1_NB_STROBES        0x0C2A, 0x121A, 0x180A
#define L1_SCAN_SETTLE       2u /* the scan's passes in which the gains still move */
#define L1_G_SCAN            L1_G_NB
#define L1_INTERFERENCE_LAST 0x212u
#define L1_MODE_SERVING      L1HW_RF_MODE_MONITOR
#define L1_MODE_MONITOR      L1HW_RF_MODE_MONITOR

/* A lower cap of the running clock holds in the camp (../sgold/l1_chip.h). */
#define L1_SEARCH_PREP_FLAG 0u
#define L1_CPU_FULL_ON_AIR 0
/* The DSP's clock stays on between the paging blocks, unless the platform sleeps. */
#ifndef L1_DSP_RESTS /* test_l1_tx_orders */
#define L1_DSP_RESTS 0
#endif
/* A call's idle frame is one like the others (gsm-l1.md fact 23). */
#define L1_IDLE_FRAME_EMPTY 0
/* How early a neighbour's idle frame starts (gsm-l1.md, "Neighbours during a call"). */
#define L1_IDLE_SHIFT 1948u
