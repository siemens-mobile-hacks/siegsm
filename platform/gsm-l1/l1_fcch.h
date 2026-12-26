/* SPDX-License-Identifier: MIT */
/*
 * The stock's rules of the FCCH and SCH search (doc/hw/gsm-l1.md fact 33): the detection threshold
 * of each try, how many there are, and when an FCCH's frequency is believed.
 * Pure, for the host tests; l1_sync.c runs the search.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define L1_FCCH_WINDOWS     12u      /* a try's frames of detection */
#define L1_FCCH_TICKS       0x120160u /* the whole search */
#define L1_FCCH_WAIT_FRAMES 6u       /* after the AFC moved */

struct l1_fcch_burst {
	bool valid;
	uint16_t quality; /* word 91 */
	int16_t freq;     /* word 93 */
	uint32_t time;    /* its first tick, on the search's clock */
};

struct l1_fcch_search {
	uint16_t threshold; /* FC_INIT's */
	int tries;
	struct l1_fcch_burst now, kept;
};

enum l1_fcch_next {
	L1_FCCH_CAMP,  /* synchronised; the frequency to the AFC */
	L1_FCCH_AFC,   /* the frequency to the AFC and L1_FCCH_WAIT_FRAMES before the next try */
	L1_FCCH_AGAIN, /* the next try at once */
};

void l1_fcch_start(struct l1_fcch_search *s);
/* A try without an FCCH, and one with. */
void l1_fcch_missed(struct l1_fcch_search *s);
void l1_fcch_found(struct l1_fcch_search *s, uint16_t quality, int16_t freq, uint32_t time);
/* The SCH behind it was received: decoded or not. */
enum l1_fcch_next l1_fcch_sch(struct l1_fcch_search *s, bool decoded);
/* No more tries after elapsed ticks. */
bool l1_fcch_over(const struct l1_fcch_search *s, uint32_t elapsed);
