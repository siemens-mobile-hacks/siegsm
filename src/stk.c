/* SPDX-License-Identifier: MIT */
/*
 * GSM 11.14 sections 5, 6 and 9, as FW89's doc/hw/stock-sim.md, section 6, has them: the profile
 * once per start of the card, FETCH when a command's answer was 91 xx, and one TERMINAL RESPONSE for
 * each command, also for those that aren't done.
 */
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include <siegsm/l23/osmo_l23_sim.h>
#include <siegsm/l23/osmo_l23_sms.h>
#include <siegsm/sim.h>
#include <siegsm/stk.h>

#include "events.h"
#include "text.h"
#include "toolkit.h"

/* General results, 11.14 12.12. */
#define DONE    0x00
#define UNABLE  0x20
#define BEYOND  0x30
#define UNKNOWN 0x31
#define BAD     0x32
#define MISSING 0x36

/* Additional information of UNABLE. */
#define ON_CALL 2

#define POLL_MIN_S 5u

/* The commands fetched in one go: a card that never ends keeps nobody waiting for ever. */
#define FETCHES 32

struct cursor {
	const uint8_t *p;
	size_t n;
};

static int tlv(struct cursor *c, struct cursor *v) {
	if (c->n < 2)
		return -EPROTO;
	int tag = *c->p++;
	size_t len = *c->p++;
	c->n -= 2;
	if (len == 0x81 && c->n && *c->p >= 0x80) {
		len = *c->p++;
		c->n--;
	} else if (len >= 0x80) {
		return -EPROTO;
	}
	if (len > c->n)
		return -EPROTO;
	*v = (struct cursor){c->p, len};
	c->p += len;
	c->n -= len;
	return tag;
}

/* The command's details, and in c what follows its device identities. */
static uint8_t head(struct cursor raw, struct cursor *c, uint8_t details[3]) {
	struct cursor v;

	if (!raw.n || raw.p[0] != 0xd0)
		return MISSING;
	if (tlv(&raw, c) < 0 || raw.n)
		return BAD;
	int tag = tlv(c, &v);
	if (tag < 0 || (tag & 127) != 1 || v.n != 3)
		return tag < 0 ? BAD : MISSING;
	memcpy(details, v.p, 3);
	tag = tlv(c, &v);
	return tag < 0 ? BAD : (tag & 127) != 2 || v.n != 2 || v.p[0] != 0x81 ? MISSING : DONE;
}

static uint8_t refusal(int rc) {
	return rc == -ENOTSUP || rc == -E2BIG ? BEYOND : BAD;
}

/* menu->count 0: the card takes its menu back. */
static uint8_t set_up_menu(struct cursor c, struct siegsm_menu *menu) {
	struct cursor v;
	size_t used = 1;
	bool title = false;

	while (c.n) {
		int tag = tlv(&c, &v);
		if (tag < 0)
			return BAD;
		unsigned type = tag & 127;
		if (type == 5) {
			if (title || menu->count)
				return BAD;
			title = true;
			used = 0;
		} else if (type == 15) {
			if (!v.n && !menu->count && !c.n)
				return DONE;
			if (v.n <= 1 || !v.p[0] || memchr(menu->ids, v.p[0], menu->count))
				return BAD;
			if (menu->count == STK_ITEMS)
				return BEYOND;
			menu->labels[menu->count] = (uint16_t)used;
			menu->ids[menu->count++] = *v.p++;
			v.n--;
		} else if (tag & 0x80) {
			return BEYOND;
		} else {
			continue;
		}
		int rc = stk_alpha(v.p, v.n, menu->strings + used, STK_TEXT - used);
		if (rc)
			return refusal(rc);
		used += strlen(menu->strings + used) + 1;
	}
	return menu->count ? DONE : MISSING;
}

static uint8_t display_text(struct cursor c, char text[STK_TEXT]) {
	struct cursor v;
	bool given = false;

	while (c.n) {
		int tag = tlv(&c, &v);
		if (tag < 0)
			return BAD;
		if ((tag & 127) == 13 && v.n > 1 && !given) {
			int rc = stk_string(v.p[0], v.p + 1, v.n - 1, text, STK_TEXT);
			if (rc)
				return refusal(rc);
			given = true;
		} else if (tag & 0x80) {
			return BEYOND;
		}
	}
	return given ? DONE : MISSING;
}

static uint8_t poll_interval(struct cursor c, unsigned *seconds) {
	struct cursor v;
	int tag = tlv(&c, &v);

	if (tag < 0)
		return BAD;
	if ((tag & 127) != 4)
		return MISSING;
	if (v.n != 2 || v.p[0] > 2 || !v.p[1])
		return BAD;
	unsigned s = v.p[0] == 0 ? v.p[1] * 60u : v.p[0] == 1 ? v.p[1] : (v.p[1] + 5u) / 10;
	*seconds = s < POLL_MIN_S ? POLL_MIN_S : s > 255 ? 255 : s;
	return DONE;
}

/* Kinds 0 to 3: the card changed its files. All are read again, whichever it names. */
static uint8_t refresh(uint8_t kind, unsigned *why) {
	if (kind == 4) /* a reset */
		return BEYOND;
	if (kind > 4)
		return BAD;
	int rc = osmo_l23_sim_refresh();
	*why = rc == -EBUSY ? ON_CALL : 0;
	return rc ? UNABLE : DONE;
}

/* The types that GSM 11.14 13.4 names. */
static bool known(uint8_t type) {
	return (type >= 0x01 && type <= 0x05) || (type >= 0x10 && type <= 0x15) ||
	       (type >= 0x20 && type <= 0x28) || (type >= 0x30 && type <= 0x35) ||
	       (type >= 0x40 && type <= 0x44);
}

static uint8_t waiting(const uint8_t *rx, int n) {
	return n >= 2 && rx[n - 2] == 0x91 ? rx[n - 1] : 0;
}

/* extra: the poll interval used, or with UNABLE what is in the way (11.14 12.12.2), else 0. The length of the card's next command, or an error. */
static int respond(const struct siegsm_stk_app *app, const uint8_t *d, uint8_t result,
        unsigned extra) {
	uint8_t cmd[22] = {0xa0, 0x14, 0, 0, 12, 0x81, 3, d[0], d[1], d[2],
	                   0x82, 2, 0x82, 0x81, 0x83, 1, result};
	uint8_t rx[2];
	size_t len = 17;

	if (result == UNABLE) {
		cmd[15] = 2;
		cmd[len++] = (uint8_t)extra;
	} else if (extra) {
		memcpy(cmd + len, (uint8_t[]){0x84, 2, 1, (uint8_t)extra}, 4);
		len += 4;
	}
	cmd[4] = (uint8_t)(len - 5);
	int n = app->send(cmd, len, rx, sizeof(rx));
	return n < 0 ? n : n != 2 || (rx[0] != 0x90 && rx[0] != 0x91) ? -EIO : waiting(rx, n);
}

/* The card's commands from the next one on. With text, up to the first DISPLAY TEXT: 0 and the text,
 * with details for the response that the card still waits for, or details[1] 0. */
static int serve(const struct siegsm_stk_app *app, uint8_t next, char *text, uint8_t *details) {
	struct siegsm_menu *menu;
	char *shown = text;

	for (unsigned i = 0; next && i < FETCHES; i++) {
		uint8_t rx[258], fetch[] = {0xa0, 0x12, 0, 0, next}, d[3] = {0}, result;
		struct cursor c;
		unsigned extra = 0;
		int n = app->send(fetch, sizeof(fetch), rx, sizeof(rx));

		if (n < 0)
			return n;
		if (n != next + 2 || rx[n - 2] != 0x90)
			return -EPROTO;
		result = head((struct cursor){rx, (size_t)n - 2}, &c, d);
		if (result == DONE) {
			switch (d[1]) {
			case 0x01:
				result = refresh(d[2], &extra);
				break;
			case 0x02: /* MORE TIME */
				break;
			case 0x03:
				result = poll_interval(c, &extra);
				if (result == DONE)
					app->poll(extra);
				break;
			case 0x04: /* POLLING OFF */
				app->poll(0);
				break;
			case 0x21:
				shown = text ? text : malloc(STK_TEXT);
				result = shown ? display_text(c, shown) : UNABLE;
				if (text && result == DONE) {
					memcpy(details, d, 3);
					if (d[2] & 0x80)
						return 0;
					details[1] = 0;
					int rc = respond(app, d, DONE, 0);
					return rc < 0 ? rc : 0;
				}
				if (!text) {
					if (result == DONE)
						app->text(shown);
					free(shown);
				}
				break;
			case 0x25:
				menu = calloc(1, sizeof(*menu));
				result = menu ? set_up_menu(c, menu) : UNABLE;
				if (result == DONE)
					app->menu(menu->count ? menu : NULL);
				free(menu);
				break;
			default:
				result = known(d[1]) ? BEYOND : UNKNOWN;
			}
		}
		int rc = respond(app, d, result, extra);
		if (rc < 0)
			return rc;
		next = (uint8_t)rc;
	}
	sim_take_proactive();
	return text ? -ENOENT : 0;
}

int siegsm_menu_select(const struct siegsm_stk_app *app, uint8_t item, char text[STK_TEXT],
        uint8_t details[3]) {
	const uint8_t env[] = {0xa0, 0xc2, 0, 0, 9, 0xd3, 7, 0x82, 2, 1, 0x81, 0x90, 1, item};
	uint8_t rx[258];

	memset(details, 0, 3);
	text[0] = 0;
	int n = app->send(env, sizeof(env), rx, sizeof(rx));
	if (n < 0)
		return n;
	sim_take_proactive();
	if (n < 2 || (rx[n - 2] != 0x90 && rx[n - 2] != 0x91))
		return -EIO;
	/* A successful envelope need not have a proactive command. */
	if (rx[n - 2] == 0x90 && !rx[n - 1])
		return -ENODATA;
	return serve(app, waiting(rx, n), text, details);
}

int siegsm_menu_done(const struct siegsm_stk_app *app, const uint8_t details[3]) {
	int next = details[1] == 0x21 ? respond(app, details, DONE, 0) : 0;

	if (next <= 0)
		return next;
	sim_take_proactive();
	return serve(app, (uint8_t)next, NULL, NULL);
}

/* ---- the card and the stack ---- */

static atomic_bool present;
static atomic_uint profiled; /* the card's start (sim_activations()) that got the profile */
static _Atomic(uint8_t *) message; /* an ENVELOPE, malloc'd */
static atomic_bool answering;      /* it is with the card */

bool siegsm_stk_ready(void) {
	return present && sim_up();
}

bool siegsm_stk_due(void) {
	return message || (siegsm_stk_ready() && (profiled != sim_activations() || sim_proactive()));
}

void toolkit_look(void) {
	if (siegsm_stk_due())
		siegsm_event_toolkit();
}

void toolkit_card(bool has) {
	present = has;
	toolkit_look();
}

/* GSM 11.14 5.2: profile and SMS-PP download, menu selection, 9E xx; UCS-2 on the display; DISPLAY
 * TEXT, MORE TIME, POLL INTERVAL, POLLING OFF, REFRESH; SET UP MENU. A card that finds this too long gets the
 * first 9 bytes. */
static void profile(const struct siegsm_stk_app *app) {
	uint8_t cmd[5 + 17] = {0xa0, 0x10, 0, 0, 17, 0x1b, 0x40, 0xe9, 0x20}, rx[258];
	int n = app->send(cmd, sizeof(cmd), rx, sizeof(rx));

	if (n >= 2 && rx[n - 2] == 0x67) {
		cmd[4] = 9;
		app->send(cmd, 5 + 9, rx, sizeof(rx));
	}
}

int toolkit_download(const uint8_t *sca, size_t sca_len, const uint8_t *tpdu, size_t bytes) {
	size_t tpdu_head = bytes > 0x7f ? 3 : 2, n = 4 + 2 + sca_len + tpdu_head + bytes;

	if (!sca_len || sca_len > 12 || !bytes || n + (n > 0x7f ? 3 : 2) > 255)
		return -EINVAL;
	if (message || answering)
		return -EBUSY;
	uint8_t *env = malloc(5 + 255), *p = env;
	if (!env)
		return -ENOMEM;
	memcpy(p, (uint8_t[]){0xa0, 0xc2, 0, 0, (uint8_t)(n + (n > 0x7f ? 3 : 2)), 0xd1}, 6);
	p += 6;
	if (n > 0x7f)
		*p++ = 0x81;
	*p++ = (uint8_t)n;
	memcpy(p, (uint8_t[]){0x82, 2, 0x83, 0x81, 0x06, (uint8_t)sca_len}, 6);
	p += 6;
	memcpy(p, sca, sca_len);
	p += sca_len;
	*p++ = 0x8b;
	if (bytes > 0x7f)
		*p++ = 0x81;
	*p++ = (uint8_t)bytes;
	memcpy(p, tpdu, bytes);
	message = env;
	if (siegsm_event_toolkit())
		return 0;
	free(atomic_exchange(&message, NULL));
	return -ENOTSUP;
}

static void download(const struct siegsm_stk_app *app) {
	uint8_t rx[258];

	answering = true;
	uint8_t *env = atomic_exchange(&message, NULL);
	int n = env ? app->send(env, 5u + env[4], rx, sizeof(rx)) : 0;
	free(env);
	if (env && n >= 2)
		osmo_l23_sms_downloaded(rx[n - 2], rx, (size_t)n - 2);
	else if (env)
		osmo_l23_sms_downloaded(0x6f, NULL, 0);
	answering = false;
}

static void ask(const struct siegsm_stk_app *app) {
	static const uint8_t status[] = {0xa0, 0xf2, 0, 0, 22};
	uint8_t rx[258];

	app->send(status, sizeof(status), rx, sizeof(rx));
}

void siegsm_stk_run(const struct siegsm_stk_app *app, bool poll) {
	unsigned start = sim_activations();

	if (siegsm_stk_ready() && profiled != start) {
		app->menu(NULL);
		app->poll(0);
		profiled = start;
		profile(app);
	}
	if (message)
		download(app);
	if (poll && siegsm_stk_ready())
		ask(app);
	/* The driver keeps what the last answer told, whoever asked. */
	serve(app, sim_take_proactive(), NULL, NULL);
}
