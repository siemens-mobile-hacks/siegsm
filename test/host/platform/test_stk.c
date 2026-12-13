/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <string.h>
#include <siegsm/stk.h>

static const uint8_t menu[] = {0xd0, 21, 0x81,3,1,0x25,0, 0x82,2,0x81,0x82,
        0x85,3,'S','I','M', 0x8f,5,9,'I','n','f','o'};
static const uint8_t display[] = {0xd0, 16, 0x81,3,2,0x21,0x80, 0x82,2,0x81,2,
        0x8d,5,8,4,0x14,4,0x30};
static unsigned calls;
static size_t truncate_at;

static int exchange(const uint8_t *cmd, size_t len, uint8_t *out, size_t cap) {
	assert(len >= 5 && cap >= 2 && cmd[0] == 0xa0);
	unsigned step = calls++ % 3;
	bool first = calls <= 3;
	size_t n = first ? sizeof(menu) : sizeof(display);
	if (truncate_at)
		n = truncate_at;
	if (!step) {
		assert(cmd[1] == (first ? 0x10 : 0xc2));
		assert(len == 5u + cmd[4]);
		if (!first)
			assert(cmd[len - 1] == 9);
		out[0] = 0x91;
		out[1] = n;
		return 2;
	}
	if (step == 1) {
		assert(cmd[1] == 0x12 && cmd[4] == n && cap >= n + 2);
		memcpy(out, first ? menu : display, n);
		out[n] = 0x90;
		out[n + 1] = 0;
		return n + 2;
	}
	assert(cmd[1] == 0x14 && len == 17 && cmd[7] == (first ? 1 : 2) && cmd[16] == 0);
	out[0] = 0x90;
	out[1] = 0;
	return 2;
}

int main(void) {
	struct siegsm_menu m;
	char text[STK_TEXT];
	uint8_t details[3];
	assert(!siegsm_menu_load(exchange, &m));
	assert(m.count == 1 && m.ids[0] == 9 && !strcmp(m.strings, "SIM"));
	assert(!strcmp(m.strings + m.labels[0], "Info"));
	assert(!siegsm_menu_select(exchange, m.ids[0], text, details));
	assert(calls == 5 && !strcmp(text, "Да"));
	assert(!siegsm_menu_done(exchange, details) && calls == 6);
	for (truncate_at = 1; truncate_at < sizeof(menu); truncate_at++) {
		calls = 0;
		assert(siegsm_menu_load(exchange, &m) == -EPROTO && !m.count);
	}
	return 0;
}
