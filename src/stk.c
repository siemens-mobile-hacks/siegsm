/* SPDX-License-Identifier: MIT */
/* GSM 11.14 sections 5, 6 and 9. Only SET UP MENU and DISPLAY TEXT. */
#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <siegsm/stk.h>

int stk_string(unsigned coding, const uint8_t *data, size_t n, char *text, size_t space);
int stk_alpha(const uint8_t *data, size_t n, char *text, size_t space);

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
	if (len == 0x81 && c->n) {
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

static int parse(struct cursor raw, struct siegsm_menu *menu, char *text, uint8_t details[3]) {
	struct cursor c, v;
	if (tlv(&raw, &c) != 0xd0 || raw.n || (tlv(&c, &v) & 127) != 1 || v.n != 3)
		return -EPROTO;
	memcpy(details, v.p, 3);
	if (details[1] != (menu ? 0x25 : 0x21))
		return -ENOTSUP;
	if ((tlv(&c, &v) & 127) != 2 || v.n != 2 || v.p[0] != 0x81)
		return -EPROTO;
	size_t used = 1;
	bool title = false, displayed = false;
	while (c.n) {
		int tag = tlv(&c, &v);
		if (tag < 0)
			return tag;
		unsigned type = tag & 127;
		if (!menu && type == 0x0d && v.n > 1 && !displayed) {
			int rc = stk_string(v.p[0], v.p + 1, v.n - 1, text, STK_TEXT);
			if (rc)
				return rc;
			displayed = true;
		} else if (menu && (type == 5 || type == 15)) {
			if (type == 5) {
				if (title || menu->count)
					return -EPROTO;
				title = true;
				used = 0;
			} else {
				if (!v.n && !menu->count)
					return -ENOENT;
				if (v.n <= 1 || !v.p[0] || memchr(menu->ids, v.p[0], menu->count))
					return -EPROTO;
				if (menu->count == STK_ITEMS)
					return -E2BIG;
				menu->labels[menu->count] = used;
				menu->ids[menu->count++] = *v.p++;
				v.n--;
			}
			int rc = stk_alpha(v.p, v.n, menu->strings + used, STK_TEXT - used);
			if (rc)
				return rc;
			used += strlen(menu->strings + used) + 1;
		} else if (tag & 0x80) {
			return -ENOTSUP;
		}
	}
	return (menu ? menu->count != 0 : displayed) ? 0 : -EPROTO;
}

/* The commands fetched for one request: a card may send others, which are refused, first. */
#define FETCHES 8

/* 0, or the length of the card's next command. */
static int respond(siegsm_apdu_fn send, const uint8_t *d, uint8_t result) {
	uint8_t cmd[] = {0xa0, 0x14, 0, 0, 12, 0x81, 3, d[0], d[1], d[2],
	                 0x82, 2, 0x82, 0x81, 0x83, 1, result};
	uint8_t rx[2];
	int n = send(cmd, sizeof(cmd), rx, sizeof(rx));
	if (n < 0)
		return n;
	if (n != 2 || (rx[0] != 0x90 && rx[0] != 0x91))
		return -EIO;
	return rx[0] == 0x91 ? rx[1] : 0;
}

static int request(siegsm_apdu_fn send, const uint8_t *cmd, size_t size,
        struct siegsm_menu *menu, char *text, uint8_t *details) {
	uint8_t rx[258];
	int n = send(cmd, size, rx, sizeof(rx));
	if (n < 0)
		return n;
	if (n != 2 || rx[0] != 0x91 || !rx[1])
		return -ENOENT;
	uint8_t next = rx[1];
	for (unsigned i = 0;; i++) {
		uint8_t fetch[] = {0xa0, 0x12, 0, 0, next};
		n = send(fetch, sizeof(fetch), rx, sizeof(rx));
		if (n < 0)
			return n;
		if (n != fetch[4] + 2 || rx[n - 2] != 0x90 || rx[n - 1])
			return -EPROTO;
		if (menu)
			memset(menu, 0, sizeof(*menu));
		int rc = parse((struct cursor){rx, n - 2u}, menu, text, details);
		if (!rc && !menu && (details[2] & 0x80))
			return 0;
		if (!details[1])
			return -EPROTO;
		int ack = respond(send, details, rc == -ENOTSUP ? 0x30 : rc && rc != -ENOENT ? 0x32 : 0);
		details[1] = 0;
		if (!rc)
			return ack < 0 ? ack : 0;
		if (ack <= 0 || i + 1 == FETCHES)
			return rc;
		next = (uint8_t)ack;
	}
}

int siegsm_menu_load(siegsm_apdu_fn send, struct siegsm_menu *menu) {
	const uint8_t profile[] = {0xa0, 0x10, 0, 0, 4, 9, 0, 1, 0x20};
	uint8_t details[3] = {0};
	memset(menu, 0, sizeof(*menu));
	int rc = request(send, profile, sizeof(profile), menu, NULL, details);
	if (rc)
		menu->count = 0;
	return rc;
}

int siegsm_menu_select(siegsm_apdu_fn send, uint8_t item, char text[STK_TEXT], uint8_t details[3]) {
	const uint8_t env[] = {0xa0, 0xc2, 0, 0, 9, 0xd3, 7, 0x82, 2, 1, 0x81, 0x90, 1, item};
	memset(details, 0, 3);
	text[0] = 0;
	return request(send, env, sizeof(env), NULL, text, details);
}

int siegsm_menu_done(siegsm_apdu_fn send, const uint8_t details[3]) {
	int ack = details[1] == 0x21 ? respond(send, details, 0) : 0;
	return ack < 0 ? ack : 0;
}
