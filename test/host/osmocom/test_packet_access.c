/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/talloc.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/gsm/gsm_utils.h>
#include <osmocom/gprs/rlcmac/rlcmac.h>
#include <osmocom/gprs/rlcmac/gre.h>
#include <osmocom/gprs/rlcmac/tbf_ul.h>
#include <osmocom/gprs/rlcmac/rlcmac_enc.h>

#include "l23_packet_access.h"

static struct osmocom_ms ms;

int osmo_l23_packet_capability(MS_RA_capability_value_t *cap) {
	return l23_packet_capability(&ms, cap);
}
static const struct log_info_cat cats[] = {{.name = "DRLCMAC", .enabled = 1, .loglevel = LOGL_NOTICE}};
static const struct log_info logs = {.cat = cats, .num_cat = 1};

static void check(uint16_t arfcn, unsigned tech, unsigned power) {
	static RlcMacUplink_t block, decoded;
	static struct gprs_rlcmac_llc_queue queue = {.queue_octets = 129};
	static struct gprs_rlcmac_entity gre = {.llc_queue = &queue};
	static struct gprs_rlcmac_ul_tbf ul;
	ul.tbf.gre = &gre;
	ms.cellsel.sel_arfcn = arfcn;
	gprs_rlcmac_enc_prepare_pkt_resource_req(&block, &ul, GPRS_RLCMAC_ACCESS_TYPE_2PHASE_ACC_REQ);
	uint8_t data[23];
	memset(data, 0x2b, sizeof(data));
	struct bitvec v = {.data = data, .data_len = sizeof(data)};
	assert(osmo_gprs_rlcmac_encode_uplink(&v, &block) == 0);
	v.cur_bit = 0;
	memset(&decoded, 0, sizeof(decoded));
	assert(osmo_gprs_rlcmac_decode_uplink(&v, &decoded) == 0);
	Packet_Resource_Request_t *req = &decoded.u.Packet_Resource_Request;
	assert(req->Channel_Request_Description.RLC_OCTET_COUNT == 129);
	if (!ms.cellsel.selected) {
		assert(!req->Exist_MS_Radio_Access_capability2);
		return;
	}
	assert(req->Exist_MS_Radio_Access_capability2);
	assert(req->MS_Radio_Access_capability2.Count_MS_RA_capability_value == 1);
	MS_RA_capability_value_t *cap = req->MS_Radio_Access_capability2.MS_RA_capability_value;
	assert(cap->IndexOfAccTech == tech);
	Content_t *c = &cap->u.Content;
	assert(c->RF_Power_Capability == power);
	assert(c->Exist_A5_bits && c->A5_bits == (ms.settings.a5_1 ? 0x40 : 0));
	assert(c->Exist_Multislot_capability && c->Multislot_capability.Exist_GPRS_multislot_class);
	assert(c->Multislot_capability.GPRS_multislot_class == 1);
	assert(!c->Multislot_capability.GPRS_Extended_Dynamic_Allocation_Capability);
	assert(!c->Multislot_capability.Exist_EGPRS_multislot_class);
}

int main(void) {
	osmo_init_logging2(talloc_named_const(NULL, 1, "packet_access"), &logs);
	osmo_gprs_rlcmac_set_log_cat(OSMO_GPRS_RLCMAC_LOGC_RLCMAC, 0);
	assert(osmo_gprs_rlcmac_init(OSMO_GPRS_RLCMAC_LOCATION_MS) == 0);
	ms.settings.class_900 = ms.settings.class_850 = 4;
	ms.settings.class_dcs = ms.settings.class_pcs = 1;
	check(1, 0, 0);
	ms.cellsel.selected = true;
	check(1, AccTech_GSMP, 4);
	ms.settings.e_gsm = ms.settings.a5_1 = 1;
	check(975, AccTech_GSME, 4);
	check(512, AccTech_GSM1800, 1);
	check(512 | ARFCN_PCS, AccTech_GSM1900, 1);
	check(128, AccTech_GSM850, 4);
	return 0;
}
