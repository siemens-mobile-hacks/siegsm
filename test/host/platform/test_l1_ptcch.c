/* SPDX-License-Identifier: MIT */
/* The continuous timing advance's frames (TS 45.002 table 6) as EL71 A0B187E0 and A0B18984 choose them. */
#include <assert.h>

#include "l1_ptcch.h"

#define ROUND 416u

int main(void) {
	for (uint8_t index = 0; index < L1_PTCCH_SLOTS; index++) {
		struct l1_ptcch p = {.index = 0xFF};
		unsigned int sent_at = 0, first_rx = 0, bursts = 0;

		l1_ptcch_set(&p, index, 3, false);
		for (uint32_t fn = 0; fn < 2 * ROUND; fn++) {
			struct l1_ptcch_frame f = l1_ptcch_frame(&p, fn, 3);
			unsigned int position = fn % ROUND;

			assert(!f.tx || position == index * 26u + 12u);
			if (f.tx && !sent_at)
				sent_at = fn;
			if (f.rx && !first_rx)
				first_rx = fn;
			/* Whole blocks, and none before a burst could be answered. */
			assert(!f.rx || (sent_at && fn % 26u == 12u));
			assert(f.first == (f.rx && fn % 104u == 12u));
			bursts += f.rx;
			assert(l1_ptcch_block_due(&p, fn) == (bursts && fn % 104u >= 91u && fn % 104u <= 93u));
			if (bursts && fn == first_rx + 79u) {
				/* bad, or no advance: the next block */
				assert(bursts == 4 && l1_ptcch_block_due(&p, fn) && !l1_ptcch_answer(&p, 64));
				assert(l1_ptcch_frame(&p, fn + 25u, 3).rx);
				assert(l1_ptcch_answer(&p, 0x80 | 63));
				assert(!l1_ptcch_frame(&p, fn + 25u, 3).rx);
				break;
			}
		}
		assert(sent_at == index * 26u + 12u);
		assert(first_rx > sent_at && first_rx - sent_at <= 4u * 26u && first_rx % 104u == 12u);
		assert(first_rx / 104u % 4u == (index / 4u + 1u) % 4u);

		/* The same index again changes nothing; another one starts over. */
		l1_ptcch_set(&p, index, 3, true);
		assert(p.sent && p.wide);
		l1_ptcch_set(&p, index ^ 1u, 3, true);
		assert(!p.sent);
		assert(!l1_ptcch_frame(&p, (index ^ 1u) * 26u + 12u, 2).tx);
		l1_ptcch_set(&p, 0xFF, 3, true);
		for (uint32_t fn = 0; fn < ROUND; fn++) {
			struct l1_ptcch_frame f = l1_ptcch_frame(&p, fn, 3);

			assert(!f.tx && !f.rx);
		}
	}
	return 0;
}
