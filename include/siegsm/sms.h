/* SPDX-License-Identifier: MIT */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* One TS 23.040 text payload. UDL counts septets for DCS 0, bytes for DCS 8. */
struct siegsm_sms_data {
	uint8_t dcs;
	uint8_t udl;
	uint8_t data[140];
	uint8_t udhi;
	uint8_t reference; /* TP-MR assigned by the sender */
	uint8_t request_report; /* TP-SRR */
};

#define SIEGSM_SMS_TEXT 481
/* At most 480 UTF-8 bytes. The worst case is a UCS-2 message with mostly
 * ASCII and one non-GSM character, at 66 characters per part. */
#define SIEGSM_SMS_PARTS 8u
/* Returns the number of TPDUs. NULL out counts without encoding. */
int siegsm_sms_split(const char *text, uint16_t ref, struct siegsm_sms_data *out);
int siegsm_sms_length(const char *text, unsigned *used, unsigned *limit);
int siegsm_sms_encode(const char *text, struct siegsm_sms_data *out);
int siegsm_sms_decode(uint8_t dcs, unsigned udl, const uint8_t *data, size_t bytes,
        char text[SIEGSM_SMS_TEXT]);
