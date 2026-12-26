/* SPDX-License-Identifier: MIT */
/* What layer 1 found out in a call or a packet transfer about the neighbours' identities
 * (GSM_L1_NEIGH_ID_IND). */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define L23_NEIGHBOURS      32u
#define L23_NEIGHBOUR_TRIES 3u    /* EL71 A0D461F6: searches in vain until a cell counts as gone */
#define L23_BSIC_NONE       0xFFu

struct l23_neighbours {
	unsigned int next;
	struct {
		bool used;
		uint16_t arfcn;
		uint8_t bsic, misses;
	} cell[L23_NEIGHBOURS];
};

static inline void l23_neighbours_clear(struct l23_neighbours *t) {
	memset(t, 0, sizeof(*t));
}

/* A search's result; bsic L23_BSIC_NONE: in vain. */
static inline void l23_neighbour_searched(struct l23_neighbours *t, uint16_t arfcn, uint8_t bsic) {
	unsigned int i = 0;

	while (i < L23_NEIGHBOURS && !(t->cell[i].used && t->cell[i].arfcn == arfcn))
		i++;
	if (i == L23_NEIGHBOURS) {
		i = t->next;
		t->next = (t->next + 1u) % L23_NEIGHBOURS;
		t->cell[i].used = true;
		t->cell[i].arfcn = arfcn;
		t->cell[i].bsic = L23_BSIC_NONE;
		t->cell[i].misses = 0;
	}
	if (bsic != L23_BSIC_NONE) {
		t->cell[i].bsic = bsic;
		t->cell[i].misses = 0;
	} else if (t->cell[i].misses < L23_NEIGHBOUR_TRIES) {
		t->cell[i].misses++;
	}
}

/* The cell's BSIC, or L23_BSIC_NONE. idle: the one read in idle, or L23_BSIC_NONE. */
static inline uint8_t l23_neighbour_bsic(const struct l23_neighbours *t, uint16_t arfcn, uint8_t idle) {
	for (unsigned int i = 0; i < L23_NEIGHBOURS; i++) {
		if (!t->cell[i].used || t->cell[i].arfcn != arfcn)
			continue;
		if (t->cell[i].misses >= L23_NEIGHBOUR_TRIES)
			return L23_BSIC_NONE;
		return t->cell[i].bsic != L23_BSIC_NONE ? t->cell[i].bsic : idle;
	}
	return idle;
}
