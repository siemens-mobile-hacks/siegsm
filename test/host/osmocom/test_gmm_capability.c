/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <string.h>

#include "gmm_pdu.c"

/* Attach and RA Update both append this LV to a partially built message. */
int main(void) {
	const uint8_t expected[] = {0x55, 10, 0x14, 0xd3, 0x02, 0x28, 0x40,
	                            0x40, 0x7c, 0x5c, 0xc8, 0x00, 0xaa};
	struct msgb *msg = msgb_alloc(64, "capability");
	assert(msg);
	memset(msg->tail, 0xff, msgb_tailroom(msg));
	msgb_put_u8(msg, 0x55);
	assert(encode_ms_ra_acc_cap(NULL, msg) == 0);
	msgb_put_u8(msg, 0xaa);
	assert(msgb_length(msg) == sizeof(expected));
	assert(memcmp(msg->data, expected, sizeof(expected)) == 0);
	msgb_free(msg);
	return 0;
}
