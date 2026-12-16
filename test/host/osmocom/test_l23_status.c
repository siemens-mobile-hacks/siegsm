/* SPDX-License-Identifier: MIT */
/* Dedicated MM service uses the most recent idle substate. */
#include <assert.h>
#include <string.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/core/linuxlist.h>

#include "osmo_l23_status.h"

LLIST_HEAD(ms_list);
static struct osmocom_ms phone;

static int registration(void) {
	struct l23_status s;
	assert(osmo_l23_status(&s) == 0);
	return s.registration;
}

int main(void) {
	struct gsm48_mmlayer *mm = &phone.mmlayer;
	llist_add(&phone.entity, &ms_list);
	phone.started = true;
	phone.subscr.sim_valid = true;
	phone.subscr.ustate = GSM_SIM_U1_UPDATED;
	strcpy(phone.subscr.imsi, "001010000001000");
	phone.cellsel.sel_cgi.lai.plmn = (struct osmo_plmn_id){.mcc = 1, .mnc = 1};
	mm->state = GSM48_MM_ST_MM_IDLE;
	mm->substate = GSM48_MM_SST_NORMAL_SERVICE;
	assert(registration() == L23_REGISTERED);
	phone.cellsel.sel_cgi.lai.plmn = (struct osmo_plmn_id){.mcc = 310, .mnc = 26};
	strcpy(phone.subscr.imsi, "310261000000000");
	assert(registration() == L23_ROAMING);
	phone.subscr.imsi[5] = '0';
	assert(registration() == L23_REGISTERED);
	strcpy(phone.subscr.imsi, "001010000001000");
	phone.cellsel.sel_cgi.lai.plmn = (struct osmo_plmn_id){.mcc = 1, .mnc = 1};
	phone.subscr.lai = phone.cellsel.sel_cgi.lai;
	phone.subscr.lai.lac = 1;
	memset(&phone.cellsel.sel_cgi, 0, sizeof(phone.cellsel.sel_cgi));
	mm->mr_substate = mm->substate;
	mm->substate = 0;
	mm->state = GSM48_MM_ST_MM_CONN_ACTIVE;
	assert(registration() == L23_REGISTERED);
	mm->state = GSM48_MM_ST_WAIT_ADD_OUT_MM_CON;
	phone.subscr.lai.plmn.mnc = 2;
	assert(registration() == L23_ROAMING);
	mm->state = GSM48_MM_ST_LOC_UPD_INIT;
	assert(registration() == L23_UNREGISTERED);
	mm->state = GSM48_MM_ST_MM_CONN_ACTIVE;
	mm->mr_substate = GSM48_MM_SST_LIMITED_SERVICE;
	assert(registration() == L23_UNREGISTERED);
	mm->mr_substate = GSM48_MM_SST_NORMAL_SERVICE;
	phone.subscr.ustate = GSM_SIM_U2_NOT_UPDATED;
	assert(registration() == L23_UNREGISTERED);
	phone.subscr.sim_valid = false;
	assert(registration() == L23_OFF);
	phone.subscr.sim_pin_required = true;
	assert(registration() == L23_PIN_REQUIRED);
	return 0;
}
