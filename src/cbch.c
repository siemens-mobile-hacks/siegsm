/* SPDX-License-Identifier: MIT */
/* TS 44.012 block sequence and TS 23.041 page header. EL71 scheduling and
 * first-block filters are documented in doc/hw/gsm-l1.md. */
#include <errno.h>
#include <pthread.h>
#include <string.h>

#include <siegsm/cbch.h>
#include "cbch.h"

struct page {
	uint8_t len, data[82];
};

struct bulletin {
	uint16_t id, serial, received;
	uint8_t dcs, total;
	struct page page[15];
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct siegsm_cbch_filter subscriptions[SIEGSM_CBCH_FILTERS];
static unsigned subscribed;
static struct bulletin assembling, latest;
/* Remember complete bulletins only so interrupted pages can be received again. */
static struct {
	uint16_t id, serial;
	uint8_t dcs, total;
} delivered[16];
static unsigned cursor;

static void forget(void) {
	assembling.total = latest.total = 0;
	memset(delivered, 0, sizeof(delivered));
	cursor = 0;
}
static struct {
	uint32_t next_fn;
	uint8_t next, index, header[6];
	struct page page;
} partial;
static uint8_t channel[3];
static bool enabled, have_cell;
static uint8_t cell[7]; /* SI3 cell identity and LAI */

static void reset(void) {
	partial.next = 0;
	forget();
	enabled = false;
}

/* A search interrupts assembly. A delivered bulletin remains readable
 * while the receiver reacquires the serving cell. */
void cbch_resync(void) {
	pthread_mutex_lock(&lock);
	partial.next = 0;
	assembling.total = 0;
	enabled = false;
	pthread_mutex_unlock(&lock);
}

void cbch_si3(const uint8_t b[23]) {
	if ((b[0] & 3) != 1 || (b[0] >> 2) < 12 || (b[0] >> 2) > 22 || b[1] != 6 || b[2] != 0x1b)
		return;
	pthread_mutex_lock(&lock);
	if (have_cell && memcmp(cell, b + 3, sizeof(cell))) {
		partial.next = 0;
		forget();
	}
	memcpy(cell, b + 3, sizeof(cell));
	have_cell = true;
	pthread_mutex_unlock(&lock);
}

void cbch_reset(void) {
	pthread_mutex_lock(&lock);
	have_cell = false;
	reset();
	pthread_mutex_unlock(&lock);
}

int siegsm_cbch_subscribe(const struct siegsm_cbch_filter *filters, unsigned count) {
	if (count > SIEGSM_CBCH_FILTERS || (count && !filters))
		return -EINVAL;
	for (unsigned i = 0; i < count; i++)
		if (filters[i].first > filters[i].last)
			return -EINVAL;
	pthread_mutex_lock(&lock);
	reset();
	if (count)
		memcpy(subscriptions, filters, count * sizeof(*filters));
	subscribed = count;
	pthread_mutex_unlock(&lock);
	return 0;
}

int siegsm_cbch_filters(struct siegsm_cbch_filter *filters, unsigned capacity) {
	if (!filters)
		return -EINVAL;
	pthread_mutex_lock(&lock);
	int rc = -ENOSPC;
	if (subscribed <= capacity) {
		memcpy(filters, subscriptions, subscribed * sizeof(*filters));
		rc = subscribed;
	}
	pthread_mutex_unlock(&lock);
	return rc;
}

/* The fixed SI4 fields occupy 13 octets including the pseudo-length.
 * Only serving-carrier subchannel 2, SDCCH/4 TN0 or SDCCH/8 TN1..3. */
bool cbch_si4(const uint8_t b[23], uint16_t arfcn, uint8_t *tsc) {
	const uint8_t *desc = b + 14;
	bool valid = (b[0] & 3) == 1 && (b[0] >> 2) >= 16 && (b[0] >> 2) <= 22 &&
	        b[1] == 6 && b[2] == 0x1c && b[13] == 0x64 &&
	        (desc[0] == 0x30 || (desc[0] >= 0x51 && desc[0] <= 0x53)) &&
	        !(desc[1] & 0x10) && ((desc[1] & 3) * 256 + desc[2]) == arfcn;
	pthread_mutex_lock(&lock);
	bool active = valid && subscribed;
	if (!active || memcmp(channel, desc, sizeof(channel)))
		reset();
	if (active) {
		memcpy(channel, desc, sizeof(channel));
		*tsc = desc[1] >> 5;
		enabled = true;
	}
	pthread_mutex_unlock(&lock);
	return active;
}

static bool accepts(uint16_t id, uint8_t dcs) {
	for (unsigned i = 0; i < subscribed; i++) {
		const struct siegsm_cbch_filter *f = subscriptions + i;
		if ((id >= f->first && id <= f->last) == f->invert)
			continue;
		uint32_t lang = f->languages;
		if ((lang & SIEGSM_CBCH_ALL_LANGUAGES) ||
		    (dcs < 16 && (lang & (1u << dcs))) ||
		    (dcs >> 4 == 2 && (lang & (1u << (16 + (dcs & 15))))) ||
		    (dcs >> 4 == 15 && lang))
			return true;
	}
	return false;
}

/* TS 23.038 section 5. The first two septets are the ISO 639 code even
 * for UCS-2. Translate it to the same filter bits as DCS groups 0 and 2. */
static bool accepts_page(const uint8_t *h) {
	uint16_t id = h[2] << 8 | h[3];
	if (h[4] != 0x10 && h[4] != 0x11)
		return accepts(id, h[4]);
	static const char codes[][3] = {
		"de", "en", "it", "fr", "es", "nl", "sv", "da", "pt", "fi", "no", "el", "tr", "hu", "pl",
		"", "cs", "he", "ar", "ru", "is"
	};
	uint8_t a = h[6] & 127, b = ((h[6] >> 7) | (h[7] << 1)) & 127;
	if (a < 'a' || a > 'z' || b < 'a' || b > 'z')
		return false;
	if (h[4] == 0x10 && (((h[7] >> 6) | (h[8] << 2)) & 127) != '\r')
		return false;
	for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++)
		if (a == codes[i][0] && b == codes[i][1])
			return accepts(id, i < 16 ? i : i + 16);
	return accepts(id, h[4]); /* only wildcard subscriptions */
}

static int alphabet(uint8_t dcs) {
	if (dcs == 0x10 || dcs == 0x11)
		return dcs == 0x10 ? 0 : 8;
	if (dcs < 16 || (dcs >> 4) == 2 || (dcs & 0xfc) == 0xf0 || (dcs & 0xec) == 0x40)
		return 0;
	if ((dcs & 0xec) == 0x48)
		return 8;
	return -ENOTSUP;
}

static bool matches(const struct bulletin *m, const uint8_t *h) {
	return m->total == (h[5] & 15) && m->serial == (h[0] << 8 | h[1]) &&
	        m->id == (h[2] << 8 | h[3]) && m->dcs == h[4];
}

static void finish_page(void) {
	const uint8_t *h = partial.header;
	if (!matches(&assembling, h)) {
		assembling.serial = h[0] << 8 | h[1];
		assembling.id = h[2] << 8 | h[3];
		assembling.dcs = h[4];
		assembling.total = h[5] & 15;
		assembling.received = 0;
	}
	assembling.page[partial.index] = partial.page;
	assembling.received |= 1u << partial.index;
	if (assembling.received == (1u << assembling.total) - 1u) {
		latest = assembling;
		delivered[cursor].id = latest.id;
		delivered[cursor].serial = latest.serial;
		delivered[cursor].dcs = latest.dcs;
		delivered[cursor].total = latest.total;
		cursor = (cursor + 1) % (sizeof(delivered) / sizeof(delivered[0]));
		assembling.total = 0;
	}
}

static int receive(uint32_t fn, bool good, const uint8_t *b) {
	unsigned seq = b[0] & 15;
	uint8_t expected = partial.next;
	partial.next = 0;
	if (!enabled || !good || (b[0] & 0x60) != 0x20 || seq > 3 || seq != (fn / 51 % 8))
		return 0;
	if (!seq) {
		const uint8_t *h = b + 1;
		unsigned page = h[5] >> 4;
		unsigned pages = h[5] & 15;
		if (!page || page > pages)
			return 0;
		for (unsigned i = 0; i < sizeof(delivered) / sizeof(delivered[0]); i++)
			if (delivered[i].total == pages && delivered[i].dcs == h[4] &&
			    delivered[i].serial == (h[0] << 8 | h[1]) && delivered[i].id == (h[2] << 8 | h[3]))
				return pages - page;
		if (!accepts_page(h))
			return pages - page;
		if (alphabet(h[4]) < 0)
			return 0;
		memcpy(partial.header, h, 6);
		partial.index = page - 1;
		partial.page.len = 16;
		memcpy(partial.page.data, b + 7, 16);
	} else {
		if (seq != expected || fn != partial.next_fn)
			return 0;
		memcpy(partial.page.data + partial.page.len, b + 1, 22);
		partial.page.len += 22;
	}
	if (b[0] & 0x10)
		finish_page();
	else if (seq < 3) {
		partial.next = seq + 1;
		partial.next_fn = fn + 51;
		return CBCH_MORE;
	}
	return 0;
}

int cbch_block(uint32_t fn, bool good, const uint8_t block[23]) {
	pthread_mutex_lock(&lock);
	int skip = receive(fn, good, block);
	pthread_mutex_unlock(&lock);
	return skip;
}

int siegsm_cbch_read(unsigned page, struct siegsm_cbch_page *out) {
	if (!out || !page)
		return -EINVAL;
	pthread_mutex_lock(&lock);
	if (page > latest.total) {
		pthread_mutex_unlock(&lock);
		return -ENOENT;
	}
	out->serial = latest.serial;
	out->id = latest.id;
	out->dcs = latest.dcs;
	out->page = page;
	out->pages = latest.total;
	struct page p = latest.page[page - 1];
	pthread_mutex_unlock(&lock);
	int coding = alphabet(out->dcs);
	unsigned skip = out->dcs == 0x11 ? 2 : 0;
	int rc = siegsm_sms_decode(coding, coding ? p.len - skip : p.len * 8 / 7,
	        p.data + skip, p.len - skip, out->text);
	if (!rc && out->dcs == 0x10)
		memmove(out->text, out->text + 3, strlen(out->text + 3) + 1);
	if (!rc) {
		size_t n = strlen(out->text);
		while (n && out->text[n - 1] == '\r')
			out->text[--n] = 0;
	}
	return rc;
}
