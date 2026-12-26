/* SPDX-License-Identifier: MIT */
/* SIM Toolkit's side to the stack (stk.c). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Layer23's thread: the card's phase is read and has the Toolkit, or the card is gone. */
void toolkit_card(bool has);
/* The layer 1 worker, after each of the stack's commands: tells the application if something is due. */
void toolkit_look(void);
/* A message for the card (SMS-PP data download). The answer comes to osmo_l23_sms_downloaded().
 * -ENOTSUP: the application has no Toolkit; -EBUSY: the one before is not answered yet. */
int toolkit_download(const uint8_t *sca, size_t sca_len, const uint8_t *tpdu, size_t bytes);
