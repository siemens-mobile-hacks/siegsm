/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdbool.h>
#include <string.h>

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

static unsigned deliveries;

static int receive(struct osmo_dlsap_prim *dp, struct lapd_msg_ctx *ctx) {
	struct msgb *msg = dp->oph.msg;
	assert(ctx->sapi == 3);
	if (dp->oph.primitive == PRIM_DL_DATA) {
		assert(dp->oph.operation == PRIM_OP_INDICATION);
		assert(msgb_l3len(msg) == 45);
		for (unsigned i = 0; i < 45; i++)
			assert(msg->l3h[i] == i);
		deliveries++;
	} else {
		assert(dp->oph.primitive == PRIM_DL_EST || dp->oph.primitive == PRIM_DL_REL);
	}
	msgb_free(msg);
	return 0;
}

static int discard(struct lapd_msg_ctx *ctx, struct msgb *msg) {
	(void)ctx;
	msgb_free(msg);
	return 0;
}

static void frame(struct lapd_datalink *dl, unsigned seq, int bytes, bool more) {
	struct lapd_msg_ctx ctx = {.dl = dl, .n201 = 20, .sapi = 3, .cr = dl->cr.rem2loc.cmd,
	        .format = bytes ? LAPD_FORM_I : LAPD_FORM_U, .s_u = 7, /* SABM */
	        .p_f = !bytes, .n_send = seq, .length = bytes, .more = more};
	struct msgb *msg = msgb_alloc(32, "SAPI 3");
	msg->l3h = msgb_put(msg, bytes);
	for (int i = 0; i < bytes; i++)
		msg->l3h[i] = seq * 20 + i;
	assert(lapd_ph_data_ind(msg, &ctx) >= 0);
}

/* Lose the final I frame on the old link. Retry on a fresh network SABM. */
static void check_restart(bool release) {
	struct lapd_datalink dl = {0};
	lapd_dl_init2(&dl, 1, 8, 251, "SMS");
	lapd_set_mode(&dl, LAPD_MODE_USER);
	dl.send_dlsap = receive;
	dl.send_ph_data_req = discard;
	deliveries = 0;
	frame(&dl, 0, 0, false);
	frame(&dl, 0, 20, true);
	frame(&dl, 1, 20, true);
	assert(dl.rcv_buffer && msgb_l3len(dl.rcv_buffer) == 40);
	if (release) {
		struct osmo_dlsap_prim dp = {0};
		osmo_prim_init(&dp.oph, 0, PRIM_DL_REL, PRIM_OP_REQUEST, msgb_alloc(8, "release"));
		dp.u.rel_req.mode = 1;
		assert(lapd_recv_dlsap(&dp, &dl.lctx) >= 0);
		assert(dl.state == LAPD_STATE_IDLE);
	}
	frame(&dl, 0, 0, false);
	frame(&dl, 0, 20, true);
	frame(&dl, 1, 20, true);
	frame(&dl, 2, 5, false);
	assert(deliveries == 1);
	lapd_dl_exit(&dl);
}

int main(void) {
	struct log_info log = {0};
	osmo_init_logging2(NULL, &log);
	check_restart(true);
	check_restart(false);
	check_suspend(16, 1, false);
	check_suspend(16, 0, true);
	check_suspend(8, 1, true);
	return 0;
}
