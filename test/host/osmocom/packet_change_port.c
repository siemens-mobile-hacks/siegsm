/* SPDX-License-Identifier: MIT */
/* The port's hooks between RLC/MAC and the L1CTL transport, for test_packet_change.c. */
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/mobile/vty.h>
#include <osmocom/bb/modem/vty.h>
#define APN_NODE (VBS_NODE + 1)
int modem_vty_apn_init(void);
#include "l23_gprs.c"

#include "packet_change.h"

struct llist_head ms_list;
void *l23_ctx;
const struct l23_app_info l23_app_info;
struct l23_global_config l23_cfg;

void gsm322_packet_access_failed(struct osmocom_ms *ms) { (void)ms; }

struct osmocom_ms *packet_change_port(void) {
	static struct osmocom_ms ms = {.cellsel.sel_arfcn = 30};

	gprs_ms = &ms;
	return &ms;
}
