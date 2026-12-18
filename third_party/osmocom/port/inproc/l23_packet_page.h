/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/gprs/rlcmac/csn1_defs.h>
#include <osmocom/gsm/gsm48.h>
#include <osmocom/gsm/gsm23003.h>

/* Class B, TS 44.060 packet paging. Retain one circuit page while the
 * packet channel releases. Never retain a pointer into the CSN.1 block. */
struct l23_packet_page {
	struct osmo_mobile_identity mi;
	struct osmo_cell_global_id cell;
	uint32_t received;
	uint8_t need;
	bool pending;
};

static inline bool page_matches(const struct osmocom_ms *ms, const struct osmo_mobile_identity *mi) {
	if (!ms->subscr.sim_valid || !ms->cellsel.selected || ms->cellsel.neighbour ||
	    ms->cellsel.state != GSM322_C3_CAMPED_NORMALLY)
		return false;
	if (mi->type == GSM_MI_TYPE_TMSI)
		return mi->tmsi != UINT32_MAX && mi->tmsi == ms->subscr.tmsi &&
		       osmo_lai_cmp(&ms->subscr.lai, &ms->cellsel.sel_cgi.lai) == 0;
	return mi->type == GSM_MI_TYPE_IMSI && mi->imsi[0] && !strcmp(ms->subscr.imsi, mi->imsi);
}

static inline bool page_record(struct l23_packet_page *page, const struct osmocom_ms *ms,
        const Packet_Paging_Request_t *req, uint32_t now) {
	if (req->Count_Repeated_Page_info > ARRAY_SIZE(req->Repeated_Page_info))
		return false;
	for (unsigned i = 0; i < req->Count_Repeated_Page_info; i++) {
		const Repeated_Page_info_t *item = &req->Repeated_Page_info[i];
		const Page_request_for_RR_conn_t *rr = &item->u.Page_req_RR;
		struct osmo_mobile_identity mi = {0};
		if (item->UnionType != 1 || rr->CHANNEL_NEEDED > 3)
			continue;
		if (rr->UnionType == 0) {
			mi.type = GSM_MI_TYPE_TMSI;
			mi.tmsi = osmo_load32be(rr->u.TMSI.TMSI);
		} else if (rr->UnionType == 1) {
			/* CSN.1 fills this field as a length and raw MI octets. */
			const uint8_t *lv = (const uint8_t *)&rr->u.Mobile_Identity;
			if (!lv[0] || lv[0] > 8 || lv[0] >= sizeof(rr->u.Mobile_Identity) ||
			    osmo_mobile_identity_decode(&mi, lv + 1, lv[0], false) < 0)
				continue;
		} else {
			continue;
		}
		if (!page_matches(ms, &mi))
			continue;
		*page = (struct l23_packet_page){.mi = mi, .cell = ms->cellsel.sel_cgi,
		        .received = now, .need = rr->CHANNEL_NEEDED, .pending = true};
		return true;
	}
	return false;
}

static inline bool page_take(struct l23_packet_page *page, const struct osmocom_ms *ms, uint32_t now) {
	if (!page->pending)
		return false;
	page->pending = false;
	/* Local expiry bound, including across a monotonic millisecond wrap. */
	return now - page->received < 5000 && !osmo_cgi_cmp(&page->cell, &ms->cellsel.sel_cgi) &&
	       page_matches(ms, &page->mi);
}
