/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/talloc.h>
#include <osmocom/gprs/rlcmac/rlcmac.h>
#include <osmocom/gprs/rlcmac/rlcmac_prim.h>
#include <osmocom/gprs/rlcmac/types.h>
#include "l23_packet_page.h"

static struct osmocom_ms ms;
static struct l23_packet_page page;
static unsigned callbacks;
static const struct log_info_cat cats[] = {{.name = "DRLCMAC", .enabled = 1, .loglevel = LOGL_NOTICE}};
static const struct log_info logs = {.cat = cats, .num_cat = 1};

bool osmo_l23_packet_page(const Packet_Paging_Request_t *req) {
	callbacks++;
	assert(req->Count_Repeated_Page_info == (callbacks == 1 ? 3 : 1));
	assert(page_record(&page, &ms, req, UINT32_MAX - 50));
	return true;
}

int main(void) {
	void *ctx = talloc_named_const(NULL, 1, "packet_page");
	osmo_init_logging2(ctx, &logs);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_RLCMAC, 0);
	assert(osmo_gprs_rlcmac_init(OSMO_GPRS_RLCMAC_LOCATION_MS) == 0);
	ms.subscr.sim_valid = true;
	ms.subscr.tmsi = 0x10203040;
	ms.cellsel.selected = true;
	ms.cellsel.state = GSM322_C3_CAMPED_NORMALLY;

	uint8_t data[23];
	memset(data, 0x2b, sizeof(data));
	struct bitvec v = {.data = data, .data_len = sizeof(data)};
	bitvec_set_uint(&v, 0x47, 8);
	bitvec_set_uint(&v, OSMO_GPRS_RLCMAC_DL_MSGT_PACKET_PAGING_REQUEST, 6);
	bitvec_set_uint(&v, 0, 4);
	unsigned page_start = v.cur_bit;
	for (unsigned i = 0; i < 3; i++) {
		bitvec_set_uint(&v, i ? 6 : 4, 3); /* more, RR or TBF, short identity */
		bitvec_set_uint(&v, i == 1 ? 0x1234 : ms.subscr.tmsi, 32);
		if (i)
			bitvec_set_uint(&v, i << 1, 3);
	}
	bitvec_set_uint(&v, 0, 1);
	struct osmo_gprs_rlcmac_prim *prim =
	        osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(4, 52, 0, 0, 0, data, sizeof(data));
	assert(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
	assert(callbacks == 1 && page.need == 2 && page.mi.type == GSM_MI_TYPE_TMSI);
	assert(page_take(&page, &ms, 5));
	assert(!page_take(&page, &ms, 6));
	ms.subscr.lai.lac++;
	assert(!page_matches(&ms, &page.mi));

	Packet_Paging_Request_t req = {.Count_Repeated_Page_info = 1};
	Repeated_Page_info_t *item = &req.Repeated_Page_info[0];
	item->UnionType = 1;
	item->u.Page_req_RR.UnionType = 1;
	const uint8_t imsi[] = {8, 0x09, 0x10, 0x10, 0, 0, 0, 0, 0x10};
	memcpy(&item->u.Page_req_RR.u.Mobile_Identity, imsi, sizeof(imsi));
	strcpy(ms.subscr.imsi, "001010000000001");
	/* Long identity on the wire, plus channel needed and no priority. */
	v.cur_bit = page_start;
	bitvec_set_uint(&v, 7, 3);
	bitvec_set_uint(&v, imsi[0], 4);
	for (unsigned i = 1; i < sizeof(imsi); i++)
		bitvec_set_uint(&v, imsi[i], 8);
	bitvec_set_uint(&v, 12, 4);
	prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(4, 56, 0, 0, 0, data, sizeof(data));
	assert(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
	assert(callbacks == 2 && page.need == 3 && page.mi.type == GSM_MI_TYPE_IMSI);
	ms.subscr.sim_valid = false;
	assert(!page_take(&page, &ms, 5));
	ms.subscr.sim_valid = true;
	assert(page_record(&page, &ms, &req, 0));
	assert(!page_take(&page, &ms, 5000));
	assert(page_record(&page, &ms, &req, 1));
	ms.cellsel.sel_cgi.cell_identity++;
	assert(!page_take(&page, &ms, 2));
	item->u.Page_req_RR.u.Mobile_Identity.Length = 0;
	assert(!page_record(&page, &ms, &req, 3));
	/* Local PCU, TN2 at FN 3245. One short RR identity, any channel. */
	uint8_t wire[23] = {0x47, 0x88, 0x31, 0x47, 0xea, 0xcf, 0x78};
	ms.subscr.lai = ms.cellsel.sel_cgi.lai;
	ms.subscr.tmsi = 0x28fd59ef;
	prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(2, 3245, 0, 0, 0, wire, sizeof(wire));
	assert(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
	assert(callbacks == 3 && page.need == 0 && page.mi.type == GSM_MI_TYPE_TMSI);
	assert(page_take(&page, &ms, 0));
	return 0;
}
