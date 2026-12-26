/* SPDX-License-Identifier: MIT */
#include "l1_ptcch.h"

#define FIRST_FRAME  12u /* of the 26-multiframe */
#define BLOCK_FRAMES 104u
#define BLOCK_LAST   90u /* the block's last burst */
#define READ_FRAMES  3u  /* the stock reads in the first only */

void l1_ptcch_set(struct l1_ptcch *p, uint8_t index, uint8_t tn, bool wide) {
	p->wide = wide;
	if (p->index == index && p->tn == tn)
		return;
	p->index = index;
	p->tn = tn;
	p->sent = p->receiving = false;
}

struct l1_ptcch_frame l1_ptcch_frame(struct l1_ptcch *p, uint32_t fn, uint8_t tn) {
	unsigned int slot = fn / 26u % L1_PTCCH_SLOTS;
	struct l1_ptcch_frame f = {0};

	if (fn % 26u != FIRST_FRAME || p->index >= L1_PTCCH_SLOTS || p->tn != tn)
		return f;
	f.tx = slot == p->index;
	p->sent |= f.tx;
	/* The first block that can know the burst: the one after the burst's own. */
	if (p->sent && slot == (p->index / 4u * 4u + 4u) % L1_PTCCH_SLOTS)
		p->receiving = true;
	f.rx = p->receiving;
	f.first = f.rx && slot % 4u == 0u;
	return f;
}

bool l1_ptcch_block_due(const struct l1_ptcch *p, uint32_t fn) {
	unsigned int after = fn % BLOCK_FRAMES - BLOCK_LAST;

	return p->receiving && after >= 1u && after <= READ_FRAMES;
}

bool l1_ptcch_answer(struct l1_ptcch *p, uint8_t octet) {
	if ((octet & 0x7Fu) > 63u)
		return false;
	p->receiving = false;
	return true;
}
