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

static const uint8_t *fetched;
static size_t fetched_len;

static int fetch(const uint8_t *cmd, size_t len, uint8_t *out, size_t cap) {
	(void)len;
	size_t n = cmd[1] == 0x12 ? fetched_len : 0;
	assert(cap >= n + 2);
	memcpy(out, fetched, n);
	out[n] = cmd[1] == 0x10 ? 0x91 : 0x90;
	out[n + 1] = cmd[1] == 0x10 ? fetched_len : 0;
	return n + 2;
}

/* The codings of TS 11.11 annex B side by side, and items that cannot be read. */
static void labels(void) {
	static const uint8_t cmd[] = {0xd0, 68, 0x81,3,1,0x25,0, 0x82,2,0x81,0x82,
	        0x85,8,0x81,4,8,0x9c,0xb5,0xbd,0xce,'!',
	        0x8f,8,1,0x82,3,4,0x10,0x84,0xb0,' ',
	        0x8f,6,2,0x80,4,0x14,4,0x30,
	        0x8f,5,3,'O','k',0xff,0xff,
	        0x8f,4,4,'A',0xc4,'B',
	        0x8f,3,5,0x81,9,
	        0x8f,6,6,0x81,200,8,0x9c,'!',
	        0x8f,6,7,0x82,1,0xd8,0,0x80};
	struct siegsm_menu m;
	uint8_t raw[sizeof(cmd)];
	memcpy(raw, cmd, sizeof(cmd));
	raw[1] = sizeof(cmd) - 2;
	fetched = raw;
	fetched_len = sizeof(raw);
	assert(!siegsm_menu_load(fetch, &m) && m.count == 7);
	const char *want[] = {"Др ", "Да", "Ok", "A\xef\xbf\xbd" "B", "", "М!", "\xef\xbf\xbd"};
	assert(!strcmp(m.strings, "Меню"));
	for (unsigned i = 0; i < 7; i++)
		assert(m.ids[i] == i + 1 && !strcmp(m.strings + m.labels[i], want[i]));
}

int main(void) {
	labels();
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
