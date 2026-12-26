/* SPDX-License-Identifier: MIT */
#pragma once

#include <osmocom/bb/common/ms.h>
#include <osmocom/core/bitvec.h>
#include <osmocom/gsm/gsm_utils.h>

unsigned int osmo_l23_ra_capability(uint8_t *out, unsigned int size);

/* The value part of the MS Radio Access Capability (TS 24.008 10.5.5.12a): the serving cell's band
 * in full, the phone's other bands as additional access technologies. The same GPRS class and
 * A5 support as the Packet Resource Request (l23_packet_access.h). Returns its octets, or 0. */
static inline unsigned int l23_ra_capability(const struct osmocom_ms *ms, uint8_t *out, unsigned int size) {
	const struct gsm_settings *set = &ms->settings;
	const struct {
		enum gsm_band band;
		bool on;
		uint8_t tech, power;
	} bands[] = {
	        {GSM_BAND_900, set->p_gsm || set->e_gsm, set->e_gsm ? 1 : 0, set->class_900},
	        {GSM_BAND_1800, set->dcs, 3, set->class_dcs},
	        {GSM_BAND_1900, set->pcs, 4, set->class_pcs},
	        {GSM_BAND_850, set->gsm_850, 7, set->class_850},
	};
	const unsigned int n = sizeof(bands) / sizeof(bands[0]);
	enum gsm_band serving;
	bool camped = ms->cellsel.selected && !gsm_arfcn2band_rc(ms->cellsel.sel_arfcn, &serving);
	unsigned int first = n, others = 0;

	for (unsigned int i = 0; i < n; i++) {
		if (!bands[i].on)
			continue;
		others++;
		if (first == n || (camped && bands[i].band == serving))
			first = i;
	}
	if (first == n || size < 13)
		return 0;
	others--;

	struct bitvec v = {.data = out, .data_len = size};
	memset(out, 0, size);
	bitvec_set_uint(&v, bands[first].tech, 4);
	bitvec_set_uint(&v, 38, 7); /* bits from here to the additional technologies */
	bitvec_set_uint(&v, bands[first].power, 3);
	bitvec_set_uint(&v, 1, 1);
	bitvec_set_uint(&v, set->a5_1 ? 0x40 : 0, 7);
	bitvec_set_uint(&v, 0x8, 4);  /* ES IND; no PS, VGCS and VBS */
	bitvec_set_uint(&v, 1, 1);
	bitvec_set_uint(&v, 0, 1);    /* no HSCSD */
	bitvec_set_uint(&v, 1, 1);
	bitvec_set_uint(&v, 1, 5);    /* GPRS multislot class */
	bitvec_set_uint(&v, 0, 7);    /* no extended dynamic allocation, SMS, ECSD, EGPRS, DTM, 8PSK, COMPACT */
	bitvec_set_uint(&v, 1, 1);    /* Release 99 */
	bitvec_set_uint(&v, 0, 7);    /* no UMTS, CDMA 2000, GERAN feature package, extended DTM */
	if (others) {
		bitvec_set_uint(&v, 1, 1);
		bitvec_set_uint(&v, 0xf, 4);
		bitvec_set_uint(&v, 10 * others + 1, 7);
		for (unsigned int i = 0; i < n; i++) {
			if (!bands[i].on || i == first)
				continue;
			bitvec_set_uint(&v, 1, 1);
			bitvec_set_uint(&v, bands[i].tech, 4);
			bitvec_set_uint(&v, bands[i].power, 3);
			bitvec_set_uint(&v, 0, 2); /* no 8PSK */
		}
		bitvec_set_uint(&v, 0, 1);
	}
	bitvec_set_uint(&v, 0, 1);
	return (v.cur_bit + 7) / 8;
}
