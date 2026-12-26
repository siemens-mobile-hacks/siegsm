/* SPDX-License-Identifier: MIT */
/* The downlink signalling failure counter (TS 45.008 6.5), fed with CCCH blocks as layer 1 does. */
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <l1ctl_proto.h>
#include <osmocom/core/application.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/signal.h>
#include <osmocom/gsm/lapdm.h>
#include <osmocom/bb/common/l1ctl.h>
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>

struct l23_global_config l23_cfg;
struct llist_head ms_list;
void *l23_ctx;
char *config_dir;
int (*l23_app_start)(void), (*l23_app_work)(void), (*l23_app_exit)(void);
int quit;

static struct osmocom_ms ms;
static unsigned int losses;

static int on_signal(unsigned int subsys, unsigned int signal, void *handler, void *data) {
	losses += signal == S_L1CTL_LOSS_IND;
	return 0;
}

static int from_lapdm(struct msgb *msg, struct lapdm_entity *le, void *ctx) {
	msgb_free(msg);
	return 0;
}

static void block(uint32_t fn, bool good) {
	struct msgb *msg = msgb_alloc_headroom(256, 32, "ccch");
	struct l1ctl_hdr *hdr = (void *)msgb_put(msg, sizeof(*hdr));
	struct l1ctl_info_dl *dl = (void *)msgb_put(msg, sizeof(*dl));
	uint8_t *data = msgb_put(msg, 23);

	msg->l1h = (void *)hdr;
	hdr->msg_type = L1CTL_DATA_IND;
	dl->chan_nr = 0x90;
	dl->frame_nr = htonl(fn);
	dl->band_arfcn = htons(63);
	dl->fire_crc = good ? 0 : 2;
	memset(data, 0x2b, 23);
	data[0] = 0x01;
	l1ctl_recv(&ms, msg);
}

/* Every CCCH block, as a phone that doesn't doze reads them: the own ones are good or bad, the
 * others the opposite. Returns the multiframe in which the cell was lost. */
static unsigned int read_ccch(unsigned int multiframes, unsigned int own_mf, unsigned int own_start,
                              bool own_good) {
	static const uint8_t starts[] = {6, 12, 16, 22, 26, 32, 36, 42, 46};
	unsigned int period = ms.cellsel.sel_si.pag_mf_periods, blocks = ms.cellsel.sel_si.ccch_conf ? 3 : 9;

	losses = 0;
	ms.meas.ds_fail = ms.meas.dsc = 90;
	for (unsigned int mf = 0; mf < multiframes; mf++) {
		for (unsigned int b = 0; b < blocks; b++) {
			bool own = mf % period == own_mf && starts[b] == own_start;
			block(mf * 51 + starts[b], own == own_good);
			if (losses)
				return mf;
		}
	}
	return multiframes;
}

int main(void) {
	struct gsm48_sysinfo *si = &ms.cellsel.sel_si;

	l23_ctx = talloc_named_const(NULL, 0, "test");
	msgb_talloc_ctx_init(l23_ctx, 0);
	osmo_init_logging2(l23_ctx, &log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	osmo_signal_register_handler(SS_L1CTL, on_signal, NULL);
	lapdm_channel_init3(&ms.lapdm_channel, LAPDM_MODE_MS, NULL, NULL, GSM_LCHAN_SDCCH, NULL);
	lapdm_channel_set_l3(&ms.lapdm_channel, from_lapdm, NULL);

	ms.cellsel.selected = 1;
	ms.cellsel.arfcn = ms.cellsel.sel_arfcn = 63;
	si->si3 = 1;

	/* Group 25 of 81: block 7 of multiframe 2 of 9. 90 / 9 = 10 is used up by the third. */
	strcpy(ms.subscr.imsi, "001010000000025");
	si->pag_mf_periods = 9;
	assert(read_ccch(300, 2, 42, false) == 2 + 2 * 9);
	assert(read_ccch(300, 2, 42, true) == 300);

	/* Group 7 of 18, multiframe 0 of 2. 45 is used up by the twelfth. */
	si->pag_mf_periods = 2;
	assert(read_ccch(300, 0, 42, false) == 11 * 2);

	/* Combined: group 7 of 18, block 1 of multiframe 2 of 6. 15 is used up by the fourth. */
	si->pag_mf_periods = 6;
	si->ccch_conf = 1;
	assert(read_ccch(300, 2, 12, false) == 2 + 3 * 6);

	/* One good block takes back one step only. */
	ms.meas.ds_fail = ms.meas.dsc = 90;
	losses = 0;
	block((2 + 0) * 51 + 12, false);
	assert(ms.meas.dsc == 11);
	block((2 + 6) * 51 + 12, true);
	assert(ms.meas.dsc == 12 && !losses);

	/* Without a SIM there is no own block: the first one of each multiframe. */
	ms.subscr.imsi[0] = 0;
	si->pag_mf_periods = 1;
	assert(read_ccch(300, 0, 6, false) == 22);
	return 0;
}
