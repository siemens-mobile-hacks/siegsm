/* SPDX-License-Identifier: MIT */
/* The PIN the recovery verifies again after a reset: the last that passed or that was set. */
#include <assert.h>
#include <string.h>

#include "../../../platform/sim/card.c"

static void answer(const uint8_t *apdu, size_t len, uint8_t sw1, uint8_t sw2) {
	note(apdu, len, (uint8_t[]){sw1, sw2}, 2);
}

int main(void) {
	const uint8_t verify[] = {0xa0, 0x20, 0, 1, 8, '1', '2', '3', '4', 255, 255, 255, 255};
	uint8_t unblock[] = {0xa0, 0x2c, 0, 0, 16, '1', '2', '3', '4', '5', '6', '7', '8',
	                     '5', '6', '7', '8', '9', 255, 255, 255};

	assert(!repeatable(0x20) && !repeatable(0x24) && !repeatable(0x26) && !repeatable(0x28) &&
	       !repeatable(0x2c));
	answer(verify, sizeof(verify), 0x98, 0x04);
	assert(!chv1_known);
	answer(verify, sizeof(verify), 0x90, 0);
	assert(chv1_known && !memcmp(chv1, verify + 5, CHV_LEN));
	/* A wrong PUK changes nothing; the right one sets its PIN. */
	answer(unblock, sizeof(unblock), 0x98, 0x04);
	assert(chv1_known && !memcmp(chv1, verify + 5, CHV_LEN));
	answer(unblock, sizeof(unblock), 0x90, 0);
	assert(chv1_known && !memcmp(chv1, unblock + 13, CHV_LEN));
	/* CHV2's commands leave CHV1 alone. */
	unblock[3] = 2;
	unblock[13] = '7';
	answer(unblock, sizeof(unblock), 0x90, 0);
	unblock[1] = 0x24;
	answer(unblock, sizeof(unblock), 0x90, 0);
	unblock[13] = '5';
	assert(chv1_known && !memcmp(chv1, unblock + 13, CHV_LEN));
	/* CHANGE CHV1 sets the new one. */
	unblock[3] = 1;
	unblock[13] = '9';
	answer(unblock, sizeof(unblock), 0x98, 0x04);
	assert(chv1_known && chv1[0] == '5');
	answer(unblock, sizeof(unblock), 0x90, 0);
	assert(chv1_known && !memcmp(chv1, unblock + 13, CHV_LEN));
	/* Off: nothing to verify; on: the PIN it was given. */
	uint8_t set[] = {0xa0, 0x26, 0, 1, 8, '9', '6', '7', '8', '9', 255, 255, 255};
	answer(set, sizeof(set), 0x90, 0);
	assert(!chv1_known);
	set[1] = 0x28;
	answer(set, sizeof(set), 0x90, 0);
	assert(chv1_known && !memcmp(chv1, set + 5, CHV_LEN));
	return 0;
}
