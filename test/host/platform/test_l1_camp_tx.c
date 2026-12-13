/* SPDX-License-Identifier: MIT */
#include <stdio.h>

#include "l1_internal.h"
struct l1_sched_state l1;
static int writes, commands;
void l1_dsp_ul_block(const uint8_t block[GSM_L1_BLOCK_BYTES]) {
	(void)block;
	writes++;
}
int l1_dsp_cch_tx(unsigned int tsc, uint8_t cipher, uint32_t fn) {
	(void)tsc;
	(void)cipher;
	(void)fn;
	commands++;
	return 0;
}
int main(void) {
	int errors = 0;
	for (int traffic = 0; traffic < 2; traffic++) {
		l1 = (struct l1_sched_state){
		        .dm = true, .dsp_ready = true, .dm_tch = traffic, .dm_sub = 2, .dm_tn = 2};
		l1.tx_acch.pending = true;
		writes = commands = 0;
		for (l1.fn = 12; l1.fn <= 13; l1.fn++)
			l1_camp_frame_tx();
		printf("traffic=%d writes=%d CCH_TX=%d pending=%d active=%d\n", traffic, writes, commands,
		       l1.tx_acch.pending, l1.tx_acch.active);
		errors += writes != !traffic || commands != !traffic || l1.tx_acch.pending != traffic ||
		          l1.tx_acch.active != !traffic;
	}
	return errors;
}
