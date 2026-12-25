/* SPDX-License-Identifier: MIT */
/* The packet channel's messages from layer 1 are freed, whether the packet FSM takes them or not. */
#include <assert.h>
#include <osmocom/core/application.h>
#include <osmocom/core/fsm.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/modem/grr.h>
#include <osmocom/bb/modem/rlcmac.h>

static uint32_t taken;

static void take(struct osmo_fsm_inst *fi, uint32_t event, void *data) {
	(void)fi;
	assert(((struct msgb *)data)->len == 4);
	taken |= 1u << event;
}

enum { IDLE, TRANSFER };

static const uint32_t events =
        1u << GRR_EV_PDCH_BLOCK_CNF | 1u << GRR_EV_PDCH_BLOCK_IND | 1u << GRR_EV_PDCH_RTS_IND;

static const struct osmo_fsm_state states[] = {
        [IDLE] = {.name = "IDLE", .out_state_mask = 1u << TRANSFER, .action = take},
        [TRANSFER] = {.name = "TRANSFER", .in_event_mask = events, .action = take},
};

static struct osmo_fsm fsm = {
        .name = "test", .states = states, .num_states = ARRAY_SIZE(states), .log_subsys = DLGLOBAL};

int main(void) {
	static struct osmocom_ms phone;
	static const struct log_info log = {0};
	void *ctx = talloc_named_const(NULL, 0, "test");
	void *msgs = msgb_talloc_ctx_init(ctx, 0);

	osmo_init_logging2(ctx, &log);
	assert(osmo_fsm_register(&fsm) == 0);
	phone.grr_fi = osmo_fsm_inst_alloc(&fsm, ctx, NULL, LOGL_DEBUG, "phone");
	assert(phone.grr_fi && modem_rlcmac_init(&phone) == 0);

	int (*const callbacks[])(struct osmocom_ms *, struct msgb *) = {
	        phone.l1_entity.l1_gprs_ul_block_cnf,
	        phone.l1_entity.l1_gprs_dl_block_ind,
	        phone.l1_entity.l1_gprs_rts_ind,
	};
	size_t before = talloc_total_blocks(msgs);
	for (int state = IDLE; state <= TRANSFER; state++) {
		if (state == TRANSFER)
			assert(osmo_fsm_inst_state_chg(phone.grr_fi, TRANSFER, 0, 0) == 0);
		for (unsigned i = 0; i < ARRAY_SIZE(callbacks); i++) {
			struct msgb *msg = msgb_alloc(64, "l1ctl rx");
			msgb_put(msg, 4);
			assert(talloc_total_blocks(msgs) == before + 1);
			assert((callbacks[i](&phone, msg) == 0) == (state == TRANSFER));
			assert(talloc_total_blocks(msgs) == before);
		}
		assert(taken == (state == TRANSFER ? events : 0));
	}
	return 0;
}
