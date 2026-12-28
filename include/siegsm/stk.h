/* SPDX-License-Identifier: MIT */
/*
 * SIM Toolkit (GSM 11.14) for the application: the SIM's menu, its texts, how often it wants to be
 * polled, and messages for the card itself. No call control. The card is told of no more than that
 * (stk.c's profile).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define STK_ITEMS 32
#define STK_TEXT 768

struct siegsm_menu {
	uint8_t count, ids[STK_ITEMS];
	uint16_t labels[STK_ITEMS];
	char strings[STK_TEXT]; /* title, then NUL-terminated UTF-8 labels */
};

typedef int (*siegsm_apdu_fn)(const uint8_t *, size_t, uint8_t *, size_t);

/* What the card's commands lead to. All of it is called by the functions below, on their thread. */
struct siegsm_stk_app {
	siegsm_apdu_fn send; /* gsm_l1_sim() */
	void (*menu)(const struct siegsm_menu *menu); /* the SIM's menu from now on; NULL: none */
	void (*text)(const char *text);  /* a text of the card outside its menu */
	/* siegsm_stk_run() is to poll the card this often from now on, 5 to 255; 0: no longer. */
	void (*poll)(unsigned seconds);
};

/*
 * The siegsm_config callback toolkit() tells that the card has something for siegsm_stk_run(): it
 * waits for its profile, has a command, or a message for it came. siegsm_stk_due() tells the same.
 * siegsm_stk_run() and the menu's functions wait for the card, for seconds if it works long: call
 * them on a thread that may block, one at a time.
 */
bool siegsm_stk_due(void);
/* The card knows the Toolkit and is in use: polling makes sense. */
bool siegsm_stk_ready(void);
/* poll: also ask the card whether it has a command. */
void siegsm_stk_run(const struct siegsm_stk_app *app, bool poll);

/* An item of the menu. 0: its text, acknowledged by siegsm_menu_done().
 * -ENODATA: the card accepted the item without asking for a display. */
int siegsm_menu_select(const struct siegsm_stk_app *app, uint8_t item, char text[STK_TEXT],
        uint8_t details[3]);
int siegsm_menu_done(const struct siegsm_stk_app *app, const uint8_t details[3]);
