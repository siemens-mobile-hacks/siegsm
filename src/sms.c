/* SPDX-License-Identifier: MIT */
/* TS 23.038 default alphabet, extension table and uncompressed UCS-2. */
#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <siegsm/sms.h>
#include <siegsm/ussd.h>

#include "text.h"

static const uint16_t alphabet[128] = {
	0x0040, 0x00a3, 0x0024, 0x00a5, 0x00e8, 0x00e9, 0x00f9, 0x00ec,
	0x00f2, 0x00c7, 0x000a, 0x00d8, 0x00f8, 0x000d, 0x00c5, 0x00e5,
	0x0394, 0x005f, 0x03a6, 0x0393, 0x039b, 0x03a9, 0x03a0, 0x03a8,
	0x03a3, 0x0398, 0x039e, 0x0000, 0x00c6, 0x00e6, 0x00df, 0x00c9,
	0x0020, 0x0021, 0x0022, 0x0023, 0x0024, 0x0025, 0x0026, 0x0027,
	0x0028, 0x0029, 0x002a, 0x002b, 0x002c, 0x002d, 0x002e, 0x002f,
	0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
	0x0038, 0x0039, 0x003a, 0x003b, 0x003c, 0x003d, 0x003e, 0x003f,
	0x00a1, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
	0x0048, 0x0049, 0x004a, 0x004b, 0x004c, 0x004d, 0x004e, 0x004f,
	0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
	0x0058, 0x0059, 0x005a, 0x00c4, 0x00d6, 0x00d1, 0x00dc, 0x00a7,
	0x00bf, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
	0x0068, 0x0069, 0x006a, 0x006b, 0x006c, 0x006d, 0x006e, 0x006f,
	0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
	0x0078, 0x0079, 0x007a, 0x00e4, 0x00f6, 0x00f1, 0x00fc, 0x00e0,
};

static const uint16_t extension[128] = {
        [10] = 12, [20] = '^', [40] = '{', [41] = '}', [47] = 92, [60] = '[',
        [61] = '~', [62] = ']', [64] = '|', [101] = 0x20ac};

static int symbol(uint16_t u) {
	for (int i = 0; i < 128; i++) {
		if (alphabet[i] == u)
			return i;
		if (extension[i] == u)
			return 128 + i;
	}
	return -1;
}

/* Non-BMP code points cannot be represented by a single UCS-2 character. */
static int next(const unsigned char **src) {
	unsigned a = *(*src)++;
	if (a < 128)
		return (int)a;
	if (a < 0xc2 || a > 0xef)
		return -EILSEQ;
	unsigned b = *(*src)++;
	if ((b & 0xc0) != 0x80)
		return -EILSEQ;
	if (a < 0xe0)
		return (int)(((a & 31) << 6) | (b & 63));
	unsigned c = *(*src)++;
	if ((c & 0xc0) != 0x80 || (a == 0xe0 && b < 0xa0) || (a == 0xed && b >= 0xa0))
		return -EILSEQ;
	return (int)(((a & 15) << 12) | ((b & 63) << 6) | (c & 63));
}

int siegsm_sms_length(const char *text, unsigned *used, unsigned *limit) {
	if (!text || !used || !limit)
		return -EINVAL;
	const unsigned char *p = (const unsigned char *)text;
	unsigned chars = 0, septets = 0;
	bool gsm = true;
	while (*p) {
		int c = next(&p);
		if (c < 0)
			return c;
		int code = symbol((uint16_t)c);
		if (code < 0)
			gsm = false;
		chars++;
		septets += code >= 128 ? 2 : 1;
	}
	*used = gsm ? septets : chars;
	*limit = gsm ? 160 : 70;
	return *used > *limit ? -E2BIG : 0;
}

static void pack(uint8_t *data, unsigned index, unsigned code) {
	unsigned bit = 7u * index, off = bit / 8, shift = bit % 8;
	data[off] |= (uint8_t)(code << shift);
	if (shift > 1)
		data[off + 1] = (uint8_t)(code >> (8 - shift));
}

static void put(struct siegsm_sms_data *out, unsigned code) {
	pack(out->data, out->udl++, code);
}

int siegsm_sms_encode(const char *text, struct siegsm_sms_data *out) {
	unsigned used, limit;
	int rc = siegsm_sms_length(text, &used, &limit);
	if (rc < 0)
		return rc;
	if (!out || !used)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->validity = 0xff;
	out->dcs = limit == 70 ? 8 : 0;
	const unsigned char *p = (const unsigned char *)text;
	while (*p) {
		uint16_t c = (uint16_t)next(&p);
		if (out->dcs == 8) {
			out->data[out->udl++] = (uint8_t)(c >> 8);
			out->data[out->udl++] = (uint8_t)c;
		} else {
			unsigned code = (unsigned)symbol(c);
			if (code >= 128)
				put(out, 27);
			put(out, code & 127);
		}
	}
	return 0;
}

int siegsm_sms_split(const char *text, uint16_t ref, struct siegsm_sms_data *out) {
	unsigned used, limit;
	int rc = siegsm_sms_length(text, &used, &limit);
	if (rc && rc != -E2BIG)
		return rc;
	if (strlen(text) >= SIEGSM_SMS_TEXT)
		return -E2BIG;
	if (!used)
		return -EINVAL;
	if (!rc) {
		if (out)
			rc = siegsm_sms_encode(text, out);
		return rc ? rc : 1;
	}

	/* The seven-octet header occupies exactly eight GSM septets. Select the
	 * alphabet once, even if only the final part needs UCS-2. */
	bool ucs = limit == 70;
	const unsigned char *p = (const unsigned char *)text;
	unsigned count = 0, left = 0;
	struct siegsm_sms_data *part = NULL;
	while (*p) {
		uint16_t c = (uint16_t)next(&p);
		unsigned code = ucs ? c : (unsigned)symbol(c);
		unsigned need = ucs || code >= 128 ? 2 : 1;
		if (left < need) {
			if (++count > SIEGSM_SMS_PARTS)
				return -E2BIG;
			left = ucs ? 133 : 152;
			if (out) {
				part = out + count - 1;
				*part = (struct siegsm_sms_data){.udhi = 1, .validity = 0xff, .dcs = ucs ? 8 : 0,
				        .udl = ucs ? 7 : 8, .data = {6, 8, 4, ref >> 8, ref & 255, 0, count}};
			}
		}
		left -= need;
		if (!part)
			continue;
		if (ucs) {
			part->data[part->udl++] = c >> 8;
			part->data[part->udl++] = c & 255;
		} else {
			if (need == 2)
				put(part, 27);
			put(part, code & 127);
		}
	}
	if (out)
		for (unsigned i = 0; i < count; i++)
			out[i].data[5] = count;
	return (int)count;
}

static char *append(char *p, uint32_t c) {
	if (c < 128) {
		*p++ = (char)c;
	} else {
		if (c < 2048) {
			*p++ = (char)(0xc0 | (c >> 6));
		} else {
			if (c < 0x10000) {
				*p++ = (char)(0xe0 | (c >> 12));
			} else {
				*p++ = (char)(0xf0 | (c >> 18));
				*p++ = (char)(0x80 | ((c >> 12) & 63));
			}
			*p++ = (char)(0x80 | ((c >> 6) & 63));
		}
		*p++ = (char)(0x80 | (c & 63));
	}
	return p;
}

/* A code point from UTF-16BE. NUL ends our strings, so it shows as U+FFFD like
 * an unpaired surrogate. */
static uint32_t utf16(const uint8_t *data, unsigned len, unsigned *used) {
	uint32_t c = (uint32_t)(data[0] << 8 | data[1]);
	*used = 2;
	if (c >= 0xd800 && c < 0xdc00 && len >= 4 && (data[2] & 0xfc) == 0xdc) {
		*used = 4;
		return 0x10000 + ((c & 0x3ff) << 10 | (uint32_t)(data[2] & 3) << 8 | data[3]);
	}
	return !c || (c >= 0xd800 && c < 0xe000) ? 0xfffd : c;
}

/* TS 23.038 6.2.1.1: an extension code outside the table shows the character
 * of the default table, a second escape a space. */
static uint16_t character(bool escaped, unsigned code) {
	uint16_t c = escaped && extension[code] ? extension[code] : alphabet[code];
	return c ? c : ' ';
}

static void decode(bool ucs, unsigned udl, const uint8_t *data, char *text) {
	char *p = text;
	bool escaped = false;
	for (unsigned i = 0, used = 1; i < udl; i += used) {
		if (ucs) {
			p = append(p, utf16(data + i, udl - i, &used));
			continue;
		}
		unsigned bit = 7 * i, off = bit / 8, shift = bit % 8;
		unsigned value = data[off] >> shift;
		if (shift > 1)
			value |= data[off + 1] << (8 - shift);
		value &= 127;
		if (!escaped && value == 27) {
			escaped = true;
			continue;
		}
		p = append(p, character(escaped, value));
		escaped = false;
	}
	*p = 0;
}

/* TS 23.038 section 4. Reserved codings count as the default alphabet and
 * compressed text as data, since its length is in octets too. */
enum siegsm_sms_coding siegsm_sms_coding(uint8_t dcs) {
	unsigned group = dcs >> 4, alphabet_bits = (dcs >> 2) & 3;
	if (group < 8) {
		if (dcs & 0x20)
			return SIEGSM_SMS_DATA;
		return alphabet_bits == 1 ? SIEGSM_SMS_DATA :
		        alphabet_bits == 2 ? SIEGSM_SMS_UCS2 : SIEGSM_SMS_GSM7;
	}
	if (group == 14)
		return SIEGSM_SMS_UCS2;
	return group == 15 && (dcs & 4) ? SIEGSM_SMS_DATA : SIEGSM_SMS_GSM7;
}

int siegsm_sms_decode(uint8_t dcs, unsigned udl, const uint8_t *data, size_t bytes,
        char text[SIEGSM_SMS_TEXT]) {
	if (!text || !data)
		return -EINVAL;
	enum siegsm_sms_coding coding = siegsm_sms_coding(dcs);
	bool octets = coding != SIEGSM_SMS_GSM7;
	if (udl > (octets ? 140 : 160) || (coding == SIEGSM_SMS_UCS2 && udl % 2) ||
	        bytes < (octets ? udl : (7 * udl + 7) / 8))
		return -EINVAL;
	if (coding == SIEGSM_SMS_DATA) {
		for (unsigned i = 0; i < udl; i++)
			text[i] = data[i] == '\n' || (data[i] >= 32 && data[i] < 127) ? (char)data[i] : '.';
		text[udl] = 0;
		return 0;
	}
	decode(octets, udl, data, text);
	return 0;
}

/* TS 23.038 section 5. 16 and 17 put a language before the text. */
int siegsm_cbs_coding(uint8_t dcs) {
	if (dcs == 0x11 || (dcs & 0xec) == 0x48)
		return 8;
	if (dcs <= 0x10 || (dcs >> 4) == 2 || (dcs & 0xfc) == 0xf0 || (dcs & 0xec) == 0x40)
		return 0;
	return -ENOTSUP;
}

/* The seven bits left over at the end are a CR, not an @ (TS 23.038 section 6.1.2.3.1). */
int siegsm_ussd_encode(const char *text, uint8_t data[SIEGSM_USSD_OCTETS], size_t *bytes) {
	if (!text || !data || !bytes)
		return -EINVAL;
	const unsigned char *p = (const unsigned char *)text;
	unsigned n = 0;
	memset(data, 0, SIEGSM_USSD_OCTETS);
	while (*p) {
		int c = next(&p), code = c < 0 ? c : symbol((uint16_t)c);
		if (code < 0)
			return -EILSEQ;
		if (n + 1 + (code >= 128) > SIEGSM_USSD_SEPTETS)
			return -E2BIG;
		if (code >= 128)
			pack(data, n++, 27);
		pack(data, n++, (unsigned)code & 127);
	}
	if (!n)
		return -EINVAL;
	if (n % 8 == 7)
		pack(data, n++, 13);
	*bytes = (n * 7 + 7) / 8;
	return 0;
}

int siegsm_ussd_decode(uint8_t dcs, const uint8_t *data, size_t bytes,
        char text[SIEGSM_USSD_TEXT]) {
	if (!text || !data || !bytes || bytes > 160)
		return -EINVAL;
	int coding = siegsm_cbs_coding(dcs);
	if (coding < 0)
		return coding;
	bool ucs = coding == 8;
	if (ucs && bytes % 2)
		return -EINVAL;
	unsigned skip = dcs == 0x11 ? 2 : 0;
	decode(ucs, ucs ? bytes - skip : bytes * 8 / 7, data + skip, text);

	/* TS 23.038 section 6.1.2.3.1. Strip the CR used as padding. */
	size_t len = strlen(text);
	if (!ucs && len && text[len - 1] == '\r' &&
	        (bytes % 7 == 0 || (len > 1 && text[len - 2] == '\r')))
		text[--len] = 0;
	/* Two letters of the language and CR. */
	if (dcs == 0x10 && len >= 3 && text[2] == '\r') {
		len -= 3;
		memmove(text, text + 3, len + 1);
	}
	for (size_t i = 0; i < len; i++)
		if (text[i] == '\r')
			text[i] = '\n';
	return len ? 0 : -EINVAL;
}

/* SIM Toolkit text uses packed or unpacked GSM characters, or UCS-2. */
int stk_string(unsigned coding, const uint8_t *data, size_t n, char *text, size_t space) {
	if (n > 255 || !space)
		return -E2BIG;
	if (coding == 0 || coding == 8) {
		size_t units = coding ? n : n * 8 / 7;
		if (coding && (n & 1))
			return -EINVAL;
		if (units * 3 >= space)
			return -E2BIG;
		decode(coding != 0, units, data, text);
		return 0;
	}
	if (coding != 4)
		return -ENOTSUP;
	bool esc = false;
	char *p = text;
	for (size_t i = 0; i < n; i++) {
		if (data[i] >= 128)
			return -EILSEQ;
		if (!esc && data[i] == 27) {
			esc = true;
			continue;
		}
		if ((size_t)(p - text) + 3 >= space)
			return -E2BIG;
		p = append(p, character(esc, data[i]));
		esc = false;
	}
	*p = 0;
	return 0;
}

/* The coding of alpha identifiers and menu items, TS 11.11 annex B: GSM characters one per
 * octet, UCS-2 after 80, or characters of one half page after 81 and 82. An octet that means
 * nothing shows as U+FFFD, so that one label does not cost the rest of a menu. */
int stk_alpha(const uint8_t *data, size_t n, char *text, size_t space) {
	unsigned kind = n && data[0] >= 0x80 && data[0] <= 0x82 ? data[0] : 0;
	uint32_t base = 0;
	char *p = text;

	if (kind == 0x80) {
		size_t end = 1;
		while (end + 1 < n && (data[end] != 0xff || data[end + 1] != 0xff)) /* the padding */
			end += 2;
		return stk_string(8, data + 1, end - 1, text, space);
	}
	if (!space)
		return -E2BIG;
	if (kind) {
		size_t head = kind == 0x81 ? 3 : 4;
		if (n < head) {
			n = 0;
		} else {
			base = kind == 0x81 ? (uint32_t)data[2] << 7 & 0x7f80 :
			                      (uint32_t)data[2] << 8 | data[3];
			n = data[1] < n - head ? data[1] : n - head;
			data += head;
		}
	}
	while (!kind && n && data[n - 1] == 0xff)
		n--;
	bool esc = false;
	for (size_t i = 0; i < n; i++) {
		if (!esc && data[i] == 27) {
			esc = true;
			continue;
		}
		if ((size_t)(p - text) + 3 >= space)
			return -E2BIG;
		uint32_t c = data[i] < 128 ? character(esc, data[i]) : base + (data[i] & 127u);
		if (data[i] >= 128 && (!kind || !c || c > 0xffff || (c >= 0xd800 && c < 0xe000)))
			c = 0xfffd;
		p = append(p, c);
		esc = false;
	}
	*p = 0;
	return 0;
}

int stk_alpha_encode(const char *text, uint8_t *data, size_t space) {
	const unsigned char *p = (const unsigned char *)text;
	bool gsm = true, page = true;
	size_t chars = 0, octets = 0, n = 0;
	unsigned base = 0;

	/* One of the characters outside the GSM alphabet, U+0000 to U+7FFF, names the half page. */
	while (*p) {
		int c = next(&p);
		if (c < 0)
			return c;
		int code = symbol((uint16_t)c);
		chars++;
		octets += code >= 128 ? 2 : 1;
		if (code >= 0)
			continue;
		page &= c < 0x8000 && (gsm || base == (unsigned)c >> 7);
		gsm = false;
		base = (unsigned)c >> 7;
	}
	page &= !gsm && octets < 256 && octets + 3 < 2 * chars + 1;
	size_t need = gsm ? octets : page ? octets + 3 : 2 * chars + 1;
	if (need > space)
		return -E2BIG;
	if (!gsm)
		data[n++] = page ? 0x81 : 0x80;
	if (page) {
		data[n++] = (uint8_t)octets;
		data[n++] = (uint8_t)base;
	}
	p = (const unsigned char *)text;
	while (*p) {
		unsigned c = (unsigned)next(&p);
		int code = symbol((uint16_t)c);
		if (!gsm && !page) {
			data[n++] = (uint8_t)(c >> 8);
			data[n++] = (uint8_t)c;
		} else if (code < 0) {
			data[n++] = (uint8_t)(128 | (c & 127));
		} else {
			if (code >= 128)
				data[n++] = 27;
			data[n++] = (uint8_t)(code & 127);
		}
	}
	return (int)n;
}
