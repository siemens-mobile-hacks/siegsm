/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include "../../../src/l1.c"

static int refusal;
static unsigned confirmations, requests, verified;
static struct gsm_l1_msg last;

int gsm_l1_request(const struct gsm_l1_msg *req) {
	requests++;
	last = *req;
	return refusal;
}

int osmo_l1ctl_inproc_rx(const uint8_t *msg, size_t len) {
	assert(len >= sizeof(struct l1ctl_hdr));
	assert(msg[0] == L1CTL_CCCH_MODE_CONF || msg[0] == L1CTL_SIM_CONF);
	confirmations++;
	return 0;
}

int gsm_l1_sim(const uint8_t *apdu, size_t len, uint8_t *resp, size_t max) {
	assert(apdu && len == 13 && max >= 2);
	resp[0] = 0x91;
	resp[1] = 10;
	return 2;
}

void siegsm_event_pin_result(enum siegsm_pin_result result, uint8_t tries) {
	assert(result == SIEGSM_PIN_OK && !tries);
	verified++;
}

void gsm_l1_tch_trace(struct gsm_l1_tch_trace *out) {
	(void)out;
	abort();
}

static int submit(uint8_t type, const void *data, size_t n) {
	uint8_t buf[MSG_MAX] = {type};
	assert(n + sizeof(struct l1ctl_hdr) <= sizeof(buf));
	memcpy(buf + sizeof(struct l1ctl_hdr), data, n);
	return request(buf, n + sizeof(struct l1ctl_hdr));
}

int main(void) {
	radio_up = true;
	struct l1ctl_ccch_mode_req ccch = {.ccch_mode = 1};
	refusal = -ENOBUFS;
	assert(submit(L1CTL_CCCH_MODE_REQ, &ccch, sizeof(ccch)) == refusal);
	assert(!confirmations);
	refusal = 0;
	assert(!submit(L1CTL_CCCH_MODE_REQ, &ccch, sizeof(ccch)));
	assert(confirmations == 1);

	uint8_t est[sizeof(struct l1ctl_info_ul) + sizeof(struct l1ctl_dm_est_req)] = {CHAN_PDCH | 2};
	struct l1ctl_dm_est_req *req = (void *)(est + sizeof(struct l1ctl_info_ul));
	req->tsc = 3;
	req->h0.band_arfcn = htons(512);
	refusal = -ENOBUFS;
	assert(submit(L1CTL_DM_EST_REQ, est, sizeof(est)) == refusal);
	assert(pdch_tn == GSM_L1_PDCH_NONE);
	refusal = 0;
	assert(!submit(L1CTL_DM_EST_REQ, est, sizeof(est)));
	assert(pdch_tn == 2 && packet_tsc == 3);

	struct l1ctl_gprs_ul_tbf_cfg_req ul = {.slotmask = 4, .tbf_ref = 5};
	assert(!submit(L1CTL_GPRS_UL_TBF_CFG_REQ, &ul, sizeof(ul)));
	ul.slotmask = 128;
	ul.tbf_ref = 7;
	refusal = -ENOBUFS;
	assert(submit(L1CTL_GPRS_UL_TBF_CFG_REQ, &ul, sizeof(ul)) == refusal);
	assert(pdch_tn == 2 && ul_slotmask == 4 && ul_ref == 5);
	assert(submit(L1CTL_DM_REL_REQ, est, sizeof(struct l1ctl_info_ul)) == refusal);
	assert(pdch_tn == 2 && ul_slotmask == 4);
	refusal = 0;
	unsigned before = requests;
	struct l1ctl_gprs_dl_tbf_cfg_req dl = {.slotmask = 20};
	assert(submit(L1CTL_GPRS_DL_TBF_CFG_REQ, &dl, sizeof(dl)) == -ENOTSUP);
	dl.slotmask = 16;
	assert(submit(L1CTL_GPRS_DL_TBF_CFG_REQ, &dl, sizeof(dl)) == -ENOTSUP);
	assert(requests == before && !dl_slotmask);
	assert(!submit(L1CTL_GPRS_UL_TBF_CFG_REQ, &ul, sizeof(ul)));
	assert(pdch_tn == 7 && last.pdch_req.tn == 7 && ul_ref == 7);
	assert(!submit(L1CTL_DM_REL_REQ, est, sizeof(struct l1ctl_info_ul)));
	assert(pdch_tn == GSM_L1_PDCH_NONE && !ul_slotmask);
	uint8_t pin[13] = {0xa0, 0x20, 0, 1, 8};
	assert(!submit(L1CTL_SIM_REQ, pin, sizeof(pin)));
	assert(verified == 1 && confirmations == 2);
	return 0;
}

bool gsm_l1_pm_channel(const struct gsm_l1_channel *c) {
	(void)c;
	abort();
}

bool gsm_l1_camped(struct gsm_l1_channel *cell, uint8_t *bsic, uint32_t *fn, int16_t *freq_err) {
	(void)cell;
	(void)bsic;
	(void)fn;
	(void)freq_err;
	abort();
}

void gsm_l1_pdch_trace(struct gsm_l1_pdch_trace *out) {
	(void)out;
	abort();
}
