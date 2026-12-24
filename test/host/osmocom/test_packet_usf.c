/* SPDX-License-Identifier: MIT */
#include <arpa/inet.h>
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <l1ctl_proto.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <siegsm/l23/osmo_l1ctl_inproc.h>

static const uint8_t slots[8] = {0xff, 0xff, 0, 1, 5, 7, 0xff, 0xff};
static unsigned sent;

static int capture_param(void *ctx, const uint8_t *msg, size_t len) {
	const struct l1ctl_hdr *h = (const void *)msg;
	const struct l1ctl_info_ul *ul = (const void *)h->data;
	const struct l1ctl_par_req *req = (const void *)(ul + 1);
	assert(len == sizeof(*h) + sizeof(*ul) + sizeof(*req));
	assert(h->msg_type == L1CTL_PARAM_REQ && ul->chan_nr == 0xc0);
	assert((uint8_t)req->ta == INPROC_TA_NONE && req->tx_power == 7);
	sent++;
	return 0;
}

static const struct osmo_l1ctl_packet_power power = {.alpha = 5, .gamma = {1, 2, 3, 4, 5, 6, 7, 8},
        .cell_alpha = 6, .t_avg_w = 13, .t_avg_t = 9, .pb = 3, .pc_meas_chan = 1};

static int capture_power(void *ctx, const uint8_t *msg, size_t len) {
	const struct l1ctl_hdr *h = (const void *)msg;
	const struct l1ctl_info_ul *ul = (const void *)h->data;
	const struct l1ctl_par_req *req = (const void *)(ul + 1);
	assert(len == sizeof(*h) + sizeof(*ul) + sizeof(*req) + sizeof(power));
	assert(h->msg_type == L1CTL_PARAM_REQ && ul->chan_nr == 0xc0);
	assert((uint8_t)req->ta == INPROC_TA_KEEP && req->tx_power == INPROC_POWER_KEEP);
	assert(!memcmp(req + 1, &power, sizeof(power)));
	sent++;
	return 0;
}

static int capture(void *ctx, const uint8_t *msg, size_t len) {
	const struct l1ctl_hdr *h = (const void *)msg;
	const struct l1ctl_gprs_ul_tbf_cfg_req *req = (const void *)h->data;
	const struct osmo_l1ctl_usf *usf = (const void *)(req + 1);
	assert(len == sizeof(*h) + sizeof(*req) + sizeof(*usf));
	assert(h->msg_type == L1CTL_GPRS_UL_TBF_CFG_REQ);
	assert(req->tbf_ref == 17 && req->slotmask == 0x3c && ntohl(req->start_fn) == 3202);
	assert(!memcmp(usf->slot, slots, sizeof(slots)));
	sent++;
	return 0;
}

int main(void) {
	struct log_info log = {0};
	osmo_init_logging2(NULL, &log);
	osmo_l1ctl_inproc_set_sink(capture, NULL);
	assert(!osmo_l1ctl_inproc_ul_tbf(NULL, 17, 0x3c, 3202, slots));
	assert(sent == 1);
	osmo_l1ctl_inproc_set_sink(capture_param, NULL);
	assert(!osmo_l1ctl_inproc_pdch_param(NULL, INPROC_TA_NONE, 7));
	assert(sent == 2);
	osmo_l1ctl_inproc_set_sink(capture_power, NULL);
	assert(!osmo_l1ctl_inproc_packet_power(NULL, &power));
	assert(sent == 3);
	return 0;
}
