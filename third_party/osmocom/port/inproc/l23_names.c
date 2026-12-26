/* SPDX-License-Identifier: MIT */
/*
 * The names of networks, from the first source that has one, in the stock's order (FW89's
 * doc/hw/stock-sim.md, section 5): EF-SPN at home, EF-PNN as EF-OPL picks it for the network and the
 * area, what the network sent, the CPHS files at home, the built-in table. All of it is written on
 * layer23's thread; a reader on another thread may see a name of two halves for one turn, but never
 * an unterminated one.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/networks.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/utils.h>
#include <osmocom/gsm/gsm23003.h>
#include <osmocom/gsm/protocol/gsm_04_08.h>
#include <osmocom/gsm/tlv.h>

#include <siegsm/l23/osmo_l23_status.h>

#include "../../../../src/text.h"
#include "l23_files.h"
#include "l23_names.h"

#define PNN_RECORDS 10
#define OPL_RECORDS 64
#define KEPT        4
#define TEXT        (24 * 3 + 1) /* the stock keeps 24 characters */
#define SHOWN       18           /* characters of a full name on the stock's idle screen */
_Static_assert(TEXT == L23_NAME_MAX, "names");

#define IE_FULL  0x43
#define IE_SHORT 0x45

struct name {
	char full[TEXT], brief[TEXT];
};

static struct {
	char spn[TEXT];
	bool spn_beside; /* the network's own name is to be shown as well */
	struct name pnn[PNN_RECORDS], cphs;
	uint8_t opl[OPL_RECORDS][8];
	unsigned opl_n;
} card;

static struct {
	struct osmo_plmn_id plmn;
	struct name name;
} kept[KEPT]; /* the newest first */

/* One line of text, at most 24 characters. */
static void tidy(char *text) {
	unsigned n = 0;

	for (char *p = text; *p; p++) {
		if (((unsigned char)*p & 0xc0) != 0x80 && n++ == 24) {
			*p = 0;
			break;
		}
		if ((unsigned char)*p < ' ')
			*p = ' ';
	}
	size_t len = strlen(text);
	while (len && text[len - 1] == ' ')
		text[--len] = 0;
}

static void keep(char to[TEXT], char *text) {
	tidy(text);
	snprintf(to, TEXT, "%s", text);
}

/* TS 24.008 10.5.3.5a, without the tag and the length. */
static void name_decode(const uint8_t *data, size_t n, char to[TEXT]) {
	char text[400];

	if (n < 2 || n > 100)
		return;
	unsigned coding = data[0] >> 4 & 7, spare = data[0] & 7;
	if (coding == 1)
		n -= !(n & 1);
	if (coding > 1 || n < 2 || stk_string(coding ? 8 : 0, data + 1, n - 1, text, sizeof(text)))
		return;
	/* Seven spare bits read as one character more. */
	size_t len = strlen(text);
	if (!coding && spare == 7 && len && text[len - 1] == '@')
		text[len - 1] = 0;
	keep(to, text);
}

static void name_element(struct name *to, uint8_t tag, const uint8_t *data, size_t n) {
	if (tag == IE_FULL)
		name_decode(data, n, to->full);
	else if (tag == IE_SHORT)
		name_decode(data, n, to->brief);
}

bool l23_names_wanted_spn(void) {
	return l23_sim_service(17);
}

bool l23_names_wanted_pnn(void) {
	return l23_sim_service(51);
}

bool l23_names_wanted_opl(void) {
	return l23_sim_service(52);
}

/* GSM 11.11 10.3.11 */
void l23_names_spn(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	char text[64];

	(void)record;
	(void)count;
	if (n < 2 || data[1] == 0xff || stk_alpha(data + 1, n > 17 ? 16 : n - 1, text, sizeof(text)))
		return;
	card.spn_beside = data[0] & 1;
	keep(card.spn, text);
}

/* TS 51.011 10.3.42 */
void l23_names_pnn(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)count;
	if (!record || record > PNN_RECORDS)
		return;
	for (size_t i = 0; i + 2 <= n && data[i] != 0xff && data[i + 1] <= n - i - 2; i += 2u + data[i + 1])
		name_element(&card.pnn[record - 1], data[i], data + i + 2, data[i + 1]);
}

/* TS 51.011 10.3.43 */
void l23_names_opl(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)count;
	if (!record || record > OPL_RECORDS)
		return;
	if (n >= 8)
		memcpy(card.opl[record - 1], data, 8);
	else
		memset(card.opl[record - 1], 0xff, 8);
	card.opl_n = record;
}

static void cphs(const uint8_t *data, size_t n, char to[TEXT]) {
	char text[128];

	if (n > 32)
		n = 32;
	for (size_t i = 0; i < n; i++)
		if (data[i] == 0xff)
			n = i;
	if (n && !stk_string(4, data, n, text, sizeof(text)))
		keep(to, text);
}

void l23_names_cphs(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)record;
	(void)count;
	cphs(data, n, card.cphs.full);
}

void l23_names_cphs_short(unsigned record, unsigned count, const uint8_t *data, size_t n) {
	(void)record;
	(void)count;
	cphs(data, n, card.cphs.brief);
}

void l23_names_forget(void) {
	memset(&card, 0, sizeof(card));
}

void l23_names_received(const uint8_t *ies, size_t len) {
	struct tlv_parsed tp;
	struct name name = {0};

	if (!ms_list.next || llist_empty(&ms_list) || len > 1024 ||
	    tlv_parse(&tp, &gsm48_mm_att_tlvdef, ies, (int)len, 0, 0) < 0)
		return;
	if (TLVP_PRESENT(&tp, GSM48_IE_NAME_LONG))
		name_element(&name, IE_FULL, TLVP_VAL(&tp, GSM48_IE_NAME_LONG), TLVP_LEN(&tp, GSM48_IE_NAME_LONG));
	if (TLVP_PRESENT(&tp, GSM48_IE_NAME_SHORT))
		name_element(&name, IE_SHORT, TLVP_VAL(&tp, GSM48_IE_NAME_SHORT),
		        TLVP_LEN(&tp, GSM48_IE_NAME_SHORT));
	if (!name.full[0] && !name.brief[0])
		return;
	const struct osmocom_ms *ms = llist_first_entry(&ms_list, struct osmocom_ms, entity);
	struct osmo_plmn_id plmn = ms->cellsel.sel_cgi.lai.plmn;
	if (!plmn.mcc) /* forgotten while a connection is up */
		plmn = ms->subscr.lai.plmn;
	unsigned i = 0;
	while (i < KEPT - 1 && osmo_plmn_cmp(&kept[i].plmn, &plmn))
		i++;
	memmove(kept + 1, kept, i * sizeof(kept[0]));
	kept[0].plmn = plmn;
	kept[0].name = name;
}

/* As the stock takes MCC 31x: some lists have a third digit 0 where the network sends two. */
static void third_digit(uint8_t d[6]) {
	if (d[0] == 3 && d[1] == 1 && d[3] < 7 && d[5] == 0)
		d[5] = 15;
}

static bool opl_network(const uint8_t *r, const struct osmo_plmn_id *plmn) {
	uint8_t bcd[3];

	osmo_plmn_to_bcd(bcd, plmn);
	const uint8_t *const from[] = {r, bcd};
	uint8_t d[2][6];
	for (unsigned i = 0; i < 2; i++) {
		const uint8_t *b = from[i];
		memcpy(d[i], (uint8_t[]){b[0] & 15, b[0] >> 4, b[1] & 15, b[2] & 15, b[2] >> 4, b[1] >> 4}, 6);
		third_digit(d[i]);
	}
	for (unsigned i = 0; i < 6; i++)
		if (d[0][i] != d[1][i] && d[0][i] != 13 && (i < 5 || (d[0][i] != 15 && d[1][i] != 15)))
			return false;
	return true;
}

/* The first record that fits decides, also when it names nothing. lac 0 or FFFE: any area. */
static const struct name *by_list(const struct osmo_plmn_id *plmn, uint16_t lac) {
	bool any = !lac || lac == GSM_LAC_RESERVED_ALL_BTS;

	for (unsigned i = 0; i < card.opl_n && i < OPL_RECORDS; i++) {
		const uint8_t *r = card.opl[i];
		if (!opl_network(r, plmn) ||
		    (!any && (lac < (r[3] << 8 | r[4]) || lac > (r[5] << 8 | r[6]))))
			continue;
		return r[7] && r[7] <= PNN_RECORDS ? &card.pnn[r[7] - 1] : NULL;
	}
	return NULL;
}

static unsigned characters(const char *text) {
	unsigned n = 0;

	for (; *text; text++)
		n += ((unsigned char)*text & 0xc0) != 0x80;
	return n;
}

/* The full name if it fits, else the short one; cut at a character when that is too long as well. Space
 * for a whole name goes by the stock's count of characters. */
static bool put(const struct name *from, char *name, size_t space) {
	if (!from || (!from->full[0] && !from->brief[0]))
		return false;
	bool fits = space < TEXT ? strlen(from->full) < space : characters(from->full) <= SHOWN;
	const char *text = from->full[0] && (fits || !from->brief[0]) ? from->full : from->brief;
	size_t n = strlen(text);
	if (n >= space) {
		n = space - 1;
		while (n && ((unsigned char)text[n] & 0xc0) == 0x80)
			n--;
	}
	memcpy(name, text, n);
	name[n] = 0;
	return true;
}

static bool built_in(const struct osmo_plmn_id *plmn, char *name, size_t space) {
	static struct osmo_plmn_id last;
	static const char *found;

	if (plmn->mcc == 1) /* test networks */
		return false;
	if (osmo_plmn_cmp(plmn, &last)) {
		const char *text = gsm_get_mnc(plmn);
		/* Without an entry it is the number. */
		found = strcmp(text, osmo_mnc_name(plmn->mnc, plmn->mnc_3_digits)) ? text : NULL;
		last = *plmn;
	}
	struct name n = {0};
	if (found)
		snprintf(n.full, sizeof(n.full), "%s", found);
	return put(&n, name, space);
}

void l23_network_name(const struct osmo_plmn_id *plmn, uint16_t lac, bool home, char *name,
        size_t space) {
	const struct name *listed;

	if (home && card.spn[0] && !card.spn_beside) {
		struct name spn = {0};
		memcpy(spn.full, card.spn, sizeof(spn.full));
		put(&spn, name, space);
		return;
	}
	listed = !card.opl_n && home ? &card.pnn[0] : by_list(plmn, lac);
	if (put(listed, name, space) || put(by_list(plmn, 0), name, space))
		return;
	for (unsigned i = 0; i < KEPT; i++)
		if (!osmo_plmn_cmp(&kept[i].plmn, plmn) && put(&kept[i].name, name, space))
			return;
	if (home && !card.spn[0] && put(&card.cphs, name, space))
		return;
	if (!built_in(plmn, name, space))
		osmo_strlcpy(name, osmo_plmn_name(plmn), space);
}

/* EL71 A08D319E: SIMs whose provider's name alone is shown on another operator's network, which stands
 * for their own (national roaming). */
static bool shared_network(const struct osmo_plmn_id *plmn, const char *imsi) {
	static const struct { char home[6]; uint16_t mcc, mnc; } pairs[] = {
	        {"21404", 214, 1}, {"26213", 262, 3}, {"26214", 262, 3}};

	for (unsigned i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++)
		if (!strncmp(imsi, pairs[i].home, 5) && plmn->mcc == pairs[i].mcc && plmn->mnc == pairs[i].mnc)
			return i != 1 || !card.spn_beside;
	return false;
}

void l23_network_names(const struct osmo_plmn_id *plmn, uint16_t lac, const char *imsi,
        struct l23_status *out) {
	bool home = out->registration == L23_REGISTERED;

	if (card.spn[0] && shared_network(plmn, imsi)) {
		struct name spn = {0};
		memcpy(spn.full, card.spn, sizeof(spn.full));
		put(&spn, out->operator, sizeof(out->operator));
		put(&spn, out->name, sizeof(out->name));
		return;
	}
	l23_network_name(plmn, lac, home, out->operator, sizeof(out->operator));
	l23_network_name(plmn, lac, home, out->name, sizeof(out->name));
	/* The stock repeats a provider that is called like the network. */
	if ((home ? card.spn_beside : out->registration == L23_ROAMING) && strcmp(card.spn, out->name))
		snprintf(out->provider, sizeof(out->provider), "%s", card.spn);
}
