/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/isdn/lapd_core.h>

static int confirmed(struct osmo_dlsap_prim *dp, struct lapd_msg_ctx *lctx) {
	(void)lctx;
	assert(dp->oph.primitive == PRIM_DL_SUSP);
	assert(dp->oph.operation == PRIM_OP_CONFIRM);
	msgb_free(dp->oph.msg);
	return 1;
}

static void check_suspend(int bytes_sent, unsigned int ack, bool expect_replay) {
	struct lapd_datalink dl = {0};
	struct osmo_dlsap_prim dp = {0};

	lapd_dl_init2(&dl, 1, 8, 251, "handover");
	dl.state = LAPD_STATE_MF_EST;
	dl.send_dlsap = confirmed;
	dl.lctx.dl = &dl;
	dl.send_buffer = msgb_alloc(16, "setup");
	dl.send_buffer->l3h = msgb_put(dl.send_buffer, 16);
	dl.send_out = bytes_sent;
	dl.v_send = 1;
	dl.v_ack = ack;
	osmo_prim_init(&dp.oph, 0, PRIM_DL_SUSP, PRIM_OP_REQUEST, msgb_alloc(8, "suspend"));
	assert(lapd_recv_dlsap(&dp, &dl.lctx) == 1);
	assert(dl.send_buffer == NULL);
	assert(!llist_empty(&dl.send_queue) == expect_replay);
	lapd_dl_exit(&dl);
}

int main(void) {
	struct log_info log = {0};
	osmo_init_logging2(NULL, &log);
	check_suspend(16, 1, false);
	check_suspend(16, 0, true);
	check_suspend(8, 1, true);
	return 0;
}
