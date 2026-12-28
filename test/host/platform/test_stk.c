/* SPDX-License-Identifier: MIT */
/* SIM Toolkit against a card that queues commands, asks for its profile and takes messages. */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <siegsm/sim.h>
#include <siegsm/stk.h>

#include "../../../src/events.h"
#include "../../../src/toolkit.h"

/* ---- the card, and the driver's memory of its last status ---- */

static const uint8_t *queue[40];
static size_t queue_len[40];
static unsigned queued, at, commands, profiles, polls;
static bool up = true, endless, long_profile = true, dead;
static unsigned starts = 1;
static uint8_t pending, results[40], responses, last_response[32], last_response_n;
static uint8_t envelope[300], envelope_n, answer[258];
static int answer_n;

bool sim_up(void) { return up; }
unsigned sim_activations(void) { return starts; }
uint8_t sim_proactive(void) { return pending; }
uint8_t sim_take_proactive(void) {
	uint8_t was = pending;
	pending = 0;
	return was;
}

static int status(uint8_t *out, size_t n) {
	bool more = at < queued;
	out[n] = more ? 0x91 : 0x90;
	out[n + 1] = pending = more ? (uint8_t)queue_len[at] : 0;
	return (int)n + 2;
}

static int card(const uint8_t *cmd, size_t len, uint8_t *out, size_t cap) {
	assert(len >= 5 && cmd[0] == 0xa0 && !cmd[2] && !cmd[3] && cap >= 2);
	commands++;
	if (dead) {
		out[0] = 0x6f;
		out[1] = 0;
		return 2;
	}
	switch (cmd[1]) {
	case 0x10:
		assert(len == 5u + cmd[4]);
		if (cmd[4] == 17 && !long_profile) {
			out[0] = 0x67;
			out[1] = 0;
			return 2;
		}
		assert(cmd[4] == (long_profile ? 17 : 9));
		assert(cmd[5] == 0x1b && !(cmd[6] & 0x02)); /* no call control */
		profiles++;
		return status(out, 0);
	case 0x12:
		assert(at < queued && cmd[4] == queue_len[at] && len == 5 && cap >= queue_len[at] + 2);
		pending = 0;
		memcpy(out, queue[at], queue_len[at]);
		out[queue_len[at]] = 0x90;
		out[queue_len[at] + 1] = 0;
		return (int)queue_len[at] + 2;
	case 0x14:
		assert(len == 5u + cmd[4] && cmd[4] >= 12 && !memcmp(cmd + 10, "\x82\2\x82\x81\x83", 5));
		results[responses++ % 40] = cmd[16];
		last_response_n = (uint8_t)len;
		memcpy(last_response, cmd, len);
		if (!endless)
			at++;
		return status(out, 0);
	case 0xc2:
		assert(len == 5u + cmd[4]);
		envelope_n = cmd[4];
		memcpy(envelope, cmd + 5, envelope_n);
		if (answer_n) {
			assert(cap >= (size_t)answer_n);
			memcpy(out, answer, (size_t)answer_n);
			return answer_n;
		}
		return status(out, 0);
	case 0xf2:
		assert(len == 5 && cap >= cmd[4] + 2u);
		polls++;
		memset(out, 0, cmd[4]);
		return status(out, cmd[4]);
	}
	abort();
}

/* ---- the application and the stack ---- */

static struct siegsm_menu menu;
static unsigned menus, texts, seconds = 99, events, downloads;
static bool has_menu, no_application;
static char shown[STK_TEXT];
static uint8_t down_sw1, down_n;

static void on_menu(const struct siegsm_menu *m) {
	menus++;
	has_menu = m;
	if (m)
		menu = *m;
}
static void on_text(const char *text) {
	texts++;
	strcpy(shown, text);
}
static void on_poll(unsigned s) { seconds = s; }
static const struct siegsm_stk_app app = {card, on_menu, on_text, on_poll};

static int refresh_rc, refreshes;
int osmo_l23_sim_refresh(void) {
	refreshes++;
	return refresh_rc;
}

bool siegsm_event_toolkit(void) {
	events++;
	return !no_application;
}
void osmo_l23_sms_downloaded(uint8_t sw1, const uint8_t *data, size_t n) {
	downloads++;
	down_sw1 = sw1;
	down_n = (uint8_t)n;
	assert(!n || !memcmp(data, answer, n));
}

static void put(const uint8_t *cmd, size_t n) {
	queue[queued] = cmd;
	queue_len[queued++] = n;
}
#define PUT(...) do { static const uint8_t c_[] = {__VA_ARGS__}; put(c_, sizeof(c_)); } while (0)
#define HEAD(n, type, q) 0xd0, 9 + (n), 0x81, 3, 1, type, q, 0x82, 2, 0x81, 0x82

static void reset(void) {
	queued = at = responses = texts = menus = polls = commands = downloads = 0;
	pending = 0;
	answer_n = 0;
}
/* The stack's command found something waiting. */
static void go(void) {
	pending = at < queued ? (uint8_t)queue_len[at] : 0;
	toolkit_look();
	assert(siegsm_stk_due() == !!pending);
	siegsm_stk_run(&app, false);
	assert(!siegsm_stk_due() && at == queued);
}

#define MENU HEAD(12, 0x25, 0), 0x85, 3, 'S', 'I', 'M', 0x8f, 5, 9, 'I', 'n', 'f', 'o'
#define TEXT(wait) HEAD(7, 0x21, wait), 0x8d, 5, 8, 4, 0x14, 4, 0x30

/* The profile once per start of a phase 2+ card, and what the card then sets up. */
static void start(void) {
	reset();
	assert(!siegsm_stk_due());
	siegsm_stk_run(&app, false);
	assert(!commands && !events);
	PUT(MENU);
	PUT(HEAD(4, 0x03, 0), 0x84, 2, 1, 30);
	toolkit_card(true);
	assert(events == 1 && siegsm_stk_due());
	siegsm_stk_run(&app, false);
	assert(profiles == 1 && at == 2 && has_menu && seconds == 30 && !siegsm_stk_due());
	assert(menu.count == 1 && menu.ids[0] == 9 && !strcmp(menu.strings, "SIM"));
	assert(!strcmp(menu.strings + menu.labels[0], "Info"));
	assert(last_response_n == 21 && !memcmp(last_response + 14, "\x83\1\0\x84\2\1\x1e", 7));
	/* Turned off and on without a new start of the card. */
	toolkit_card(false);
	assert(!siegsm_stk_ready() && !siegsm_stk_due());
	toolkit_card(true);
	assert(siegsm_stk_ready() && !siegsm_stk_due());
	/* A reset card has forgotten all of it. */
	reset();
	starts++;
	long_profile = false;
	assert(siegsm_stk_due());
	siegsm_stk_run(&app, false);
	assert(profiles == 2 && commands == 2 && !has_menu && !seconds && !siegsm_stk_due());
	/* A card that is gone gets nothing. */
	starts++;
	up = false;
	assert(!siegsm_stk_due());
	up = true;
	dead = true;
	siegsm_stk_run(&app, false);
	assert(!siegsm_stk_due());
	dead = false;
}

static void polling(void) {
	static const struct { uint8_t unit, n; unsigned s; } cases[] = {
	        {1, 1, 5}, {1, 30, 30}, {0, 1, 60}, {0, 4, 240}, {0, 5, 255}, {2, 255, 26}, {2, 74, 7}};
	for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
		uint8_t cmd[] = {HEAD(4, 0x03, 0), 0x84, 2, cases[i].unit, cases[i].n};
		reset();
		put(cmd, sizeof(cmd));
		go();
		assert(!results[0] && seconds == cases[i].s && last_response[20] == cases[i].s);
	}
	reset();
	PUT(HEAD(4, 0x03, 0), 0x84, 2, 1, 0);
	PUT(HEAD(4, 0x03, 0), 0x84, 2, 3, 1);
	PUT(HEAD(3, 0x03, 0), 0x84, 1, 1);
	PUT(HEAD(0, 0x03, 0));
	go();
	assert(seconds == 7 && results[0] == 0x32 && results[1] == 0x32 && results[2] == 0x32 &&
	       results[3] == 0x32 && last_response_n == 17);
	/* A poll finds the card's command. */
	reset();
	PUT(HEAD(0, 0x04, 0));
	assert(!siegsm_stk_due());
	siegsm_stk_run(&app, true);
	assert(polls == 1 && at == 1 && !results[0] && !seconds);
	reset();
	siegsm_stk_run(&app, true);
	assert(polls == 1 && commands == 1);
}

/* The codings of TS 11.11 annex B side by side, and items that cannot be read. */
static void labels(void) {
	reset();
	PUT(HEAD(62, 0x25, 0),
	    0x85, 8, 0x81, 4, 8, 0x9c, 0xb5, 0xbd, 0xce, '!',
	    0x8f, 8, 1, 0x82, 3, 4, 0x10, 0x84, 0xb0, ' ',
	    0x8f, 6, 2, 0x80, 4, 0x14, 4, 0x30,
	    0x8f, 5, 3, 'O', 'k', 0xff, 0xff,
	    0x8f, 4, 4, 'A', 0xc4, 'B',
	    0x8f, 3, 5, 0x81, 9,
	    0x8f, 6, 6, 0x81, 200, 8, 0x9c, '!',
	    0x8f, 6, 7, 0x82, 1, 0xd8, 0, 0x80);
	go();
	const char *want[] = {"Др ", "Да", "Ok", "A\xef\xbf\xbd" "B", "", "М!", "\xef\xbf\xbd"};
	assert(!results[0] && menu.count == 7 && !strcmp(menu.strings, "Меню"));
	for (unsigned i = 0; i < 7; i++)
		assert(menu.ids[i] == i + 1 && !strcmp(menu.strings + menu.labels[i], want[i]));
	/* The menu taken back; a broken one leaves the last. */
	reset();
	PUT(MENU);
	PUT(HEAD(6, 0x25, 0), 0x8f, 4, 0, 'B', 'a', 'd');
	PUT(HEAD(0, 0x25, 0));
	go();
	assert(has_menu && menus == 1 && results[1] == 0x32 && results[2] == 0x36);
	reset();
	PUT(HEAD(7, 0x25, 0), 0x85, 3, 'S', 'I', 'M', 0x8f, 0);
	go();
	assert(!has_menu && !results[0]);
}

/* The stock's answers (doc/hw/stock-sim.md, REFRESH). */
static void refreshing(void) {
	reset();
	PUT(HEAD(0, 0x01, 0));
	PUT(HEAD(9, 0x01, 1), 0x92, 7, 1, 0x3f, 0, 0x7f, 0x20, 0x6f, 7);
	PUT(HEAD(0, 0x01, 2));
	PUT(HEAD(0, 0x01, 3));
	go();
	assert(refreshes == 4 && !results[0] && !results[1] && !results[2] && !results[3]);
	reset();
	PUT(HEAD(0, 0x01, 4));
	PUT(HEAD(0, 0x01, 5));
	go();
	assert(refreshes == 4 && results[0] == 0x30 && results[1] == 0x32);
	reset();
	refresh_rc = -EBUSY;
	PUT(HEAD(0, 0x01, 0));
	go();
	assert(results[0] == 0x20 && last_response_n == 18 && last_response[15] == 2 && last_response[17] == 2);
	reset();
	refresh_rc = -ENOTCONN;
	PUT(HEAD(0, 0x01, 0));
	go();
	assert(results[0] == 0x20 && last_response[17] == 0);
	refresh_rc = 0;
}

/* Each command gets one answer, whatever it is. */
static void refusals(void) {
	reset();
	PUT(HEAD(3, 0x05, 0), 0x99, 1, 4);
	PUT(HEAD(0, 0x10, 0)); /* SET UP CALL */
	PUT(HEAD(0, 0x01, 4)); /* REFRESH: reset */
	PUT(HEAD(0, 0x77, 0));
	PUT(HEAD(0, 0x02, 0));
	PUT(0x55, 0);
	PUT(0xd0, 0x81, 3, 1, 2, 3);
	PUT(0xd0);
	PUT(0xd0, 5, 0x81, 3, 1, 0x21, 0);
	PUT(TEXT(0));
	PUT(HEAD(4, 0x21, 0), 0x8d, 2, 0x99, 'x');
	PUT(HEAD(0, 0x21, 0));
	go();
	assert(!memcmp(results, "\x30\x30\x30\x31\0\x36\x32\x32\x32\0\x30\x36", 12) && responses == 12);
	assert(texts == 1 && !strcmp(shown, "Да"));
	/* Every cut of a menu: an answer and no menu. */
	static const uint8_t whole[] = {MENU};
	for (size_t n = 1; n < sizeof(whole); n++) {
		uint8_t *cut = malloc(n);
		memcpy(cut, whole, n);
		reset();
		put(cut, n);
		go();
		assert(responses == 1 && results[0] && !menus);
		free(cut);
	}
	/* No end to it. */
	reset();
	PUT(HEAD(0, 0x05, 0));
	endless = true;
	pending = (uint8_t)queue_len[0];
	siegsm_stk_run(&app, false);
	assert(responses == 32 && !siegsm_stk_due());
	endless = false;
}

static void selection(void) {
	char text[STK_TEXT];
	uint8_t details[3];

	reset();
	PUT(HEAD(0, 0x20, 0)); /* PLAY TONE, before the text */
	PUT(TEXT(0x80));
	PUT(TEXT(0));
	assert(!siegsm_menu_select(&app, 9, text, details) && !strcmp(text, "Да"));
	assert(envelope_n == 9 && !memcmp(envelope, "\xd3\7\x82\2\1\x81\x90\1\x09", 9));
	assert(responses == 1 && results[0] == 0x30 && details[1] == 0x21);
	/* The answer once it is read, then the card goes on. */
	assert(!siegsm_menu_done(&app, details) && at == 3 && responses == 3 && !results[1] && texts == 1);
	/* A text that waits for nobody. */
	reset();
	PUT(TEXT(0));
	assert(!siegsm_menu_select(&app, 9, text, details) && responses == 1 && !details[1]);
	assert(!siegsm_menu_done(&app, details) && responses == 1);
	/* No text. */
	reset();
	PUT(HEAD(0, 0x05, 0));
	assert(siegsm_menu_select(&app, 9, text, details) == -ENOENT && responses == 1);
	reset();
	assert(siegsm_menu_select(&app, 9, text, details) == -ENODATA && !responses && !details[1]);
	dead = true;
	assert(siegsm_menu_select(&app, 9, text, details) == -EIO && !responses);
	dead = false;
}

static void messages(void) {
	uint8_t sca[13] = {0x91, 0x21, 0x43}, tpdu[256];

	memset(tpdu, 0xa5, sizeof(tpdu));
	reset();
	assert(!toolkit_download(sca, 3, tpdu, 0x7f - 11) && siegsm_stk_due());
	assert(toolkit_download(sca, 3, tpdu, 20) == -EBUSY);
	memcpy(answer, "\1\2\3\x9f\3", 5);
	answer_n = 5;
	siegsm_stk_run(&app, false);
	assert(downloads == 1 && down_sw1 == 0x9f && down_n == 3 && !siegsm_stk_due());
	assert(envelope_n == 2 + 0x7f && envelope[0] == 0xd1 && envelope[1] == 0x7f);
	assert(!memcmp(envelope + 2, "\x82\2\x83\x81\6\3\x91\x21\x43\x8b\x74\xa5", 12));
	/* One octet more, and both lengths in two octets. */
	answer_n = 0;
	assert(!toolkit_download(sca, 3, tpdu, 0x80 - 11));
	siegsm_stk_run(&app, false);
	assert(downloads == 2 && down_sw1 == 0x90 && !down_n);
	assert(envelope_n == 3 + 0x80 && envelope[1] == 0x81 && envelope[2] == 0x80);
	assert(!toolkit_download(sca, 12, tpdu, 164));
	siegsm_stk_run(&app, false);
	assert(envelope[envelope_n - 165] == 164 && envelope[envelope_n - 166] == 0x81);
	/* The card answers with a command. */
	PUT(HEAD(0, 0x02, 0));
	assert(!toolkit_download(sca, 3, tpdu, 20));
	siegsm_stk_run(&app, false);
	assert(downloads == 4 && down_sw1 == 0x91 && at == 1);
	dead = true;
	assert(!toolkit_download(sca, 3, tpdu, 20));
	siegsm_stk_run(&app, false);
	assert(downloads == 5 && down_sw1 == 0x6f);
	dead = false;
	assert(toolkit_download(sca, 0, tpdu, 20) == -EINVAL && toolkit_download(sca, 13, tpdu, 20) == -EINVAL);
	assert(toolkit_download(sca, 3, tpdu, 0) == -EINVAL && toolkit_download(sca, 3, tpdu, 255) == -EINVAL);
	no_application = true;
	assert(toolkit_download(sca, 3, tpdu, 20) == -ENOTSUP && !siegsm_stk_due());
	no_application = false;
}

int main(void) {
	start();
	polling();
	labels();
	refreshing();
	refusals();
	selection();
	messages();
	return 0;
}
