/* SPDX-License-Identifier: MIT */
/* card.c tells sim_info.c what it does with the card, all of it under the card's lock. */
#ifndef SIEGSM_PLATFORM_SIM_RECORD_H
#define SIEGSM_PLATFORM_SIM_RECORD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <siegsm/sim_info.h>

/* One exchange's end: resp and n as transfer() returned them. */
void sim_record_exchange(const uint8_t *apdu, size_t len, const uint8_t *resp, int n,
        unsigned int nulls, uint32_t took_us);
/* sim_apdu()'s first try failed; then whether a repeat went through, and whether the card starts at
 * all: a PIN isn't sent twice, and is lost with a card that works. */
void sim_record_failed(const uint8_t *apdu, int err);
void sim_record_repair(bool worked, bool answers);
/* The card is switched off: lost, if that is because the last command had no answer. */
void sim_record_stop(void);
/* A reset to repair, and why. */
void sim_record_reset(int err);
/* Before an activation: the line's parity errors since the last one, which it clears. */
void sim_record_parity(unsigned int errors);
/* An activation's end, and that of a whole start with its attempts. */
void sim_record_attempt(bool worked);
void sim_record_start(const struct sim_status *s);
void sim_record_clock_stop(void);
/* What sim_info() adds from card.c's own state. */
void sim_record_read(struct sim_info *out);

#endif
