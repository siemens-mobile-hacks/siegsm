/* SPDX-License-Identifier: MIT */
/*
 * The carriers a packet assignment names, as the EL71 finds them (A0E11AE2, A0D3ADE0; FW89's
 * doc/hw/gsm-layer3.md): one ARFCN, or a hopping sequence given in one of three ways:
 *   indirect   the number of a list: SI13's (14), or that of the last assignment (15). The lists 0 to 13
 *              are a PBCCH's, which no cell has.
 *   direct 1   a GPRS Mobile Allocation: a choice from the cell allocation (SI1)
 *   direct 2   the channels themselves, as a Frequency List
 */
#include <errno.h>
#include <string.h>

#include <osmocom/core/utils.h>
#include <osmocom/gsm/gsm48_ie.h>

#include "l23_packet_carriers.h"

#define MA_NUMBER_SI13 14
#define MA_NUMBER_LAST 15
#define CELL_CHANNEL   0x01 /* struct gsm_sysinfo_freq's mask: FREQ_TYPE_SERV */
#define ARFCNS         1024u

static struct {
	uint8_t hsn, len; /* the IMMEDIATE ASSIGNMENT's */
	uint8_t alloc[8];
	bool listed; /* a later one's, in chosen */
	uint8_t chosen[ARFCNS / 8];
} last;

static bool is_chosen(const uint8_t *chosen, unsigned arfcn) {
	return chosen[arfcn / 8] >> arfcn % 8 & 1;
}

static void choose(uint8_t *chosen, unsigned arfcn) {
	chosen[arfcn / 8] |= (uint8_t)(1u << arfcn % 8);
}

void l23_packet_first_carriers(uint8_t hsn, const uint8_t *alloc, uint8_t len) {
	last.hsn = hsn;
	last.len = OSMO_MIN(len, sizeof(last.alloc));
	last.listed = false;
	if (last.len)
		memcpy(last.alloc, alloc, last.len);
}

/* TS 44.018 10.5.2.21: the last bit stands for the lowest channel of the cell, ARFCN 0 for the highest. */
static void from_bitmap(const struct gsm48_sysinfo *si, const uint8_t *alloc, unsigned len, uint8_t *chosen) {
	for (unsigned i = 1, j = 0; i <= ARFCNS && j < len * 8; i++) {
		unsigned arfcn = i % ARFCNS;

		if (!(si->freq[arfcn].mask & CELL_CHANNEL))
			continue;
		if (alloc[len - 1 - j / 8] >> j % 8 & 1)
			choose(chosen, arfcn);
		j++;
	}
}

/* TS 44.060 12.10a. RFL_NUMBERs name lists of a PBCCH. */
static int from_mobile_allocation(const struct gsm48_sysinfo *si, const GPRS_Mobile_Allocation_t *m, uint8_t *chosen) {
	const ARFCN_index_list_t *removed = &m->u.ARFCN_index_list;
	unsigned n = 0;

	if (m->ElementsOf_RFL_NUMBER)
		return -EINVAL;
	if (m->UnionType == 0) {
		from_bitmap(si, m->u.MA.MA_BITMAP, (m->u.MA.MA_BitLength + 7u) / 8u, chosen);
		return 0;
	}
	for (unsigned i = 1; i <= ARFCNS; i++) {
		unsigned arfcn = i % ARFCNS;

		if (!(si->freq[arfcn].mask & CELL_CHANNEL))
			continue;
		if (!memchr(removed->ARFCN_INDEX, (int)n, removed->ElementsOf_ARFCN_INDEX))
			choose(chosen, arfcn);
		n++;
	}
	for (unsigned i = 0; i < removed->ElementsOf_ARFCN_INDEX; i++) {
		if (removed->ARFCN_INDEX[i] >= n)
			return -EINVAL;
	}
	return 0;
}

static int from_indirect(const struct gsm48_sysinfo *si, const SI13_RestOctets_t *si13,
                         const Indirect_encoding_t *f, uint8_t *hsn, uint8_t *chosen) {
	if (f->MA_NUMBER == MA_NUMBER_LAST) {
		*hsn = last.hsn;
		if (last.listed)
			memcpy(chosen, last.chosen, sizeof(last.chosen));
		else
			from_bitmap(si, last.alloc, last.len, chosen);
		return 0;
	}
	if (f->MA_NUMBER != MA_NUMBER_SI13 || !si13 || !si13->Exist_MA)
		return -EINVAL;
	if (f->Exist_CHANGE_MARK && f->CHANGE_MARK.CHANGE_MARK_1 != si13->SI13_CHANGE_MARK &&
	    !(f->CHANGE_MARK.Exist_CHANGE_MARK_2 && f->CHANGE_MARK.CHANGE_MARK_2 == si13->SI13_CHANGE_MARK))
		return -EINVAL;
	*hsn = si13->GPRS_Mobile_Allocation.HSN;
	return from_mobile_allocation(si, &si13->GPRS_Mobile_Allocation, chosen);
}

static int from_list(const Direct_encoding_2_t *f, uint8_t *chosen) {
	static struct gsm_sysinfo_freq channels[ARFCNS]; /* too large for the stack */
	const uint8_t len = OSMO_MIN(f->Length_of_MA_Frequency_List, sizeof(f->MA_Frequency_List));

	if (gsm48_decode_freq_list(channels, f->MA_Frequency_List, len, 0xce, CELL_CHANNEL))
		return -EINVAL;
	for (unsigned arfcn = 0; arfcn < ARFCNS; arfcn++) {
		if (channels[arfcn].mask & CELL_CHANNEL)
			choose(chosen, arfcn);
	}
	return 0;
}

int l23_packet_carriers(const struct gsm48_sysinfo *si, uint16_t arfcn, const SI13_RestOctets_t *si13,
                        const Frequency_Parameters_t *f, struct osmo_l1ctl_packet_assignment *a) {
	uint8_t chosen[ARFCNS / 8] = {0};
	int rc;

	a->has_carriers = 1;
	a->tsc = f->TSC;
	a->hopping = f->UnionType != 0;
	a->hsn = a->maio = a->n = 0;
	switch (f->UnionType) {
	case 0:
		a->ma[a->n++] = gsm_arfcn_refer_pcs(arfcn, si, f->u.ARFCN);
		return 0;
	case 1:
		a->maio = f->u.Indirect_encoding.MAIO;
		rc = from_indirect(si, si13, &f->u.Indirect_encoding, &a->hsn, chosen);
		break;
	case 2:
		a->maio = f->u.Direct_encoding_1.MAIO;
		a->hsn = f->u.Direct_encoding_1.GPRS_Mobile_Allocation.HSN;
		rc = from_mobile_allocation(si, &f->u.Direct_encoding_1.GPRS_Mobile_Allocation, chosen);
		break;
	default:
		a->maio = f->u.Direct_encoding_2.MAIO;
		a->hsn = f->u.Direct_encoding_2.HSN;
		rc = from_list(&f->u.Direct_encoding_2, chosen);
		break;
	}
	if (rc)
		return rc;
	/* The index in the list starts at the lowest ARFCN, 0 included. */
	for (unsigned i = 0; i < ARFCNS; i++) {
		if (!is_chosen(chosen, i))
			continue;
		if (a->n == ARRAY_SIZE(a->ma))
			return -EINVAL;
		a->ma[a->n++] = gsm_arfcn_refer_pcs(arfcn, si, (uint16_t)i);
	}
	if (a->maio >= a->n)
		return -EINVAL;
	if (f->UnionType != 1) {
		last.hsn = a->hsn;
		last.listed = true;
		memcpy(last.chosen, chosen, sizeof(chosen));
	}
	return 0;
}
