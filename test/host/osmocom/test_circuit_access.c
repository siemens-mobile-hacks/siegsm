/* SPDX-License-Identifier: MIT */
/* RR asks for a circuit-switched channel: what the packet side has going ends, and it stays quiet.
 * And what layer 1 measured reaches the packet reports. */
#include <osmocom/bb/mobile/vty.h>
#include <osmocom/bb/modem/vty.h>
/* As in the phone's build (patches/modem-gprs-in-mobile.patch). */
#define APN_NODE (VBS_NODE + 1)
int modem_vty_apn_init(void);
#include "l23_gprs.c"

#include <assert.h>
#include <osmocom/core/application.h>

struct llist_head ms_list;
void *l23_ctx;

static unsigned left;

bool osmo_l23_rlcmac_network_reselects(void) { return false; }
void osmo_l23_rlcmac_leave_channel(void) { left++; }
struct gprs_rlcmac_ctx *g_rlcmac_ctx;

/* The channel is left before the cell selection looks at the packet FSM. */
static unsigned lost;
void gsm322_packet_access_failed(struct osmocom_ms *ms) {
	assert(ms == gprs_ms && left == 1);
	lost++;
}

static const struct gsm_l1_pdch_quality measured = {
        .c_value = 37, .sign_var = 11, .i_level = {0xFF, 3, 0xFF, 0xFF, 0, 0xFF, 0xFF, 15}};

void gsm_l1_pdch_quality(struct gsm_l1_pdch_quality *q) { *q = measured; }

static void test_quality(void) {
	uint8_t c = 0, var = 0, i_level[8] = {0};

	osmo_l23_packet_quality(&c, &var, i_level);
	assert(c == measured.c_value && var == measured.sign_var);
	assert(!memcmp(i_level, measured.i_level, sizeof(i_level)));
}

int main(void) {
#define TO(s) {.name = #s, .out_state_mask = 1u << GRR_ST_PACKET_NOT_READY | 1u << s}
	static const struct osmo_fsm_state states[] = {
	        [GRR_ST_PACKET_NOT_READY] = TO(GRR_ST_PACKET_NOT_READY),
	        [GRR_ST_PACKET_IDLE] = TO(GRR_ST_PACKET_IDLE),
	        [GRR_ST_PACKET_ACCESS] = TO(GRR_ST_PACKET_ACCESS),
	        [GRR_ST_PACKET_TRANSFER] = TO(GRR_ST_PACKET_TRANSFER),
	};
	static struct osmo_fsm fsm = {.name = "GRR", .states = states, .num_states = ARRAY_SIZE(states)};
	static struct osmocom_ms ms, other;
	extern const struct log_info log_info;

	test_quality();
	osmo_init_logging2(NULL, &log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	assert(!osmo_fsm_register(&fsm));
	ms.grr_fi = other.grr_fi = osmo_fsm_inst_alloc(&fsm, NULL, NULL, LOGL_DEBUG, NULL);
	gprs_ms = &ms;

	osmo_l23_gprs_circuit_access(&other);
	assert(!osmo_l23_packet_access_blocked());

	ms.grr_fi->state = GRR_ST_PACKET_IDLE;
	osmo_l23_gprs_circuit_access(&ms);
	assert(osmo_l23_packet_access_blocked() && !left && ms.grr_fi->state == GRR_ST_PACKET_IDLE);

	/* an access that waits for its assignment */
	ms.grr_fi->state = GRR_ST_PACKET_ACCESS;
	osmo_l23_gprs_circuit_access(&ms);
	assert(!left && ms.grr_fi->state == GRR_ST_PACKET_NOT_READY);

	circuit_priority = false;
	ms.grr_fi->state = GRR_ST_PACKET_TRANSFER;
	osmo_l23_gprs_circuit_access(&ms);
	assert(left == 1 && osmo_l23_packet_access_blocked());

	left = 0;
	osmo_l23_packet_cell_lost();
	assert(left == 1 && lost == 1);
	gprs_ms = NULL;
	osmo_l23_packet_cell_lost();
	assert(left == 1 && lost == 1);
	return 0;
}
