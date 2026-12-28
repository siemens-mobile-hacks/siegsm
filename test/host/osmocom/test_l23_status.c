/* SPDX-License-Identifier: MIT */
/* Dedicated MM service uses the most recent idle substate. */
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/core/linuxlist.h>

#include <siegsm/l23/osmo_l23_cell.h>
#include <siegsm/l23/osmo_l23_status.h>
#include "l23_files.h"
#include "l23_names.h"
#include "l23_paging.h"

LLIST_HEAD(ms_list);
int osmo_port_select_main(int polling);
int arfcn2index(uint16_t arfcn) {
	return arfcn & 1023;
}
static struct osmocom_ms phone;

/* A card without names. */
bool l23_sim_service(unsigned service) {
	(void)service;
	return false;
}

static struct l23_status status(void) {
	struct l23_status s;
	assert(osmo_l23_status(&s) == 0);
	return s;
}

static int registration(void) {
	return status().registration;
}

static int sent;
static struct osmo_l1ctl_paging received;

static int publish(const struct osmo_l1ctl_paging *p) {
	received = *p;
	return ++sent == 2 ? -1 : 0;
}

static void check_paging(void) {
	struct l23_paging_cache cache = {0};
	struct osmo_l1ctl_paging plan = {.arfcn = 517, .period = 9, .protected_mf = 2};
	l23_publish_paging(&cache, plan, publish);
	l23_publish_paging(&cache, plan, publish);
	assert(sent == 1);
	cache.refresh = true;
	l23_publish_paging(&cache, plan, publish);
	assert(sent == 2 && cache.refresh);
	l23_publish_paging(&cache, plan, publish);
	assert(sent == 3 && !cache.refresh && received.protected_mf == 2);
	cache.refresh = true;
	l23_publish_paging(&cache, (struct osmo_l1ctl_paging){0}, publish);
	assert(sent == 4 && received.arfcn == 517 && !received.period);

	struct gsm322_cellsel *cs = &phone.cellsel;
	struct gsm48_sysinfo *si = &cs->sel_si;
	cs->selected = 1;
	cs->state = GSM322_C3_CAMPED_NORMALLY;
	cs->sel_arfcn = 63;
	si->si3 = 1;
	for (unsigned combined = 0; combined <= 1; combined++) {
		si->ccch_conf = combined;
		unsigned blocks = combined ? 3 : 9;
		for (unsigned period = 2; period <= 9; period++) {
			si->pag_mf_periods = period;
			unsigned cycle = blocks * period;
			for (unsigned suffix = 0; suffix < 1000; suffix++) {
				char *imsi = phone.subscr.imsi;
				imsi[12] = '0' + suffix / 100;
				imsi[13] = '0' + suffix / 10 % 10;
				imsi[14] = '0' + suffix % 10;
				struct osmo_l1ctl_paging p = l23_paging(&phone, false);
				assert(p.arfcn == 63 && p.period == period && p.combined == combined);
				for (unsigned mf = 0; mf < period; mf++) {
					unsigned first = mf * blocks;
					bool primary = suffix % cycle == first;
					bool extended = (suffix + 2) % cycle == first;
					assert(!!(p.protected_mf & (1u << mf)) == (primary || extended));
				}
			}
		}
	}
	assert(!l23_paging(&phone, true).period);
	/* Reserved AGCH blocks: the paging blocks are the ones after them, block zero never one. */
	unsigned blocks = si->ccch_conf ? 3 : 9;
	for (unsigned res = 1; res < blocks; res++) {
		si->bs_ag_blks_res = res;
		struct osmo_l1ctl_paging p = l23_paging(&phone, false);
		unsigned count = (blocks - res) * si->pag_mf_periods;
		unsigned group = 999 % count, extended = (group + 2) % count; /* the IMSI ends in 999 */
		assert(p.period && !p.protected_mf);
		assert(p.block == group / (blocks - res) * blocks + res + group % (blocks - res));
		assert(p.extended == extended / (blocks - res) * blocks + res + extended % (blocks - res));
	}
	si->bs_ag_blks_res = blocks;
	assert(!l23_paging(&phone, false).period);
	si->bs_ag_blks_res = 0;
	si->ccch_conf = 2;
	assert(!l23_paging(&phone, false).period);
	si->ccch_conf = 0;
	si->si3 = 0;
	assert(!l23_paging(&phone, false).period);
	si->si3 = 1;
	/* Limited service (no location updating: the receive-only boots) camped normally or on any
	   cell keeps the plan; normal service on any cell, or another substate, doesn't. */
	phone.mmlayer.substate = GSM48_MM_SST_LIMITED_SERVICE;
	assert(l23_paging(&phone, false).period);
	cs->state = GSM322_C7_CAMPED_ANY_CELL;
	assert(l23_paging(&phone, false).period);
	phone.mmlayer.substate = GSM48_MM_SST_NORMAL_SERVICE;
	assert(!l23_paging(&phone, false).period);
	phone.mmlayer.substate = GSM48_MM_SST_ATTEMPT_UPDATE;
	cs->state = GSM322_C3_CAMPED_NORMALLY;
	assert(!l23_paging(&phone, false).period);
	phone.mmlayer.substate = GSM48_MM_SST_NORMAL_SERVICE;
	assert(l23_paging(&phone, false).period);
	phone.subscr.imsi[3] = '?';
	assert(!l23_paging(&phone, false).period);
	strcpy(phone.subscr.imsi, "001010000001000");
	cs->selected = 0;
	assert(!l23_paging(&phone, false).period);
}

/* A camp whose location updates fail: the level stays the cell's through each attempt, and the
   registration says whether an attempt failed yet. */
static void check_camped(void) {
	struct gsm48_mmlayer *mm = &phone.mmlayer;
	struct gsm322_cellsel *cs = &phone.cellsel;

	phone.subscr.sim_pin_required = false;
	phone.subscr.sim_valid = true;
	cs->selected = 1;
	cs->sel_arfcn = 42;
	cs->rla_c_dbm = -70;
	mm->state = GSM48_MM_ST_MM_IDLE;
	mm->substate = GSM48_MM_SST_LOC_UPD_NEEDED;
	struct l23_status s = status();
	assert(s.registration == L23_UNREGISTERED && s.signal == 4 && s.update == L23_UPDATE_PENDING);
	/* The attempt: the cell unselected while the connection is set up. */
	mm->state = GSM48_MM_ST_WAIT_RR_CONN_LUPD;
	cs->selected = 0;
	s = status();
	assert(s.signal == 4 && s.update == L23_UPDATE_PENDING);
	/* Released: T3211 runs, the cell is synced again and has no level yet. */
	mm->state = GSM48_MM_ST_MM_IDLE;
	mm->substate = GSM48_MM_SST_ATTEMPT_UPDATE;
	mm->start_t3211 = 1;
	cs->selected = 1;
	cs->rla_c_dbm = -128;
	s = status();
	assert(s.signal == 4 && s.update == L23_UPDATE_FAILED);
	/* The next attempt: still failed until a registration. */
	mm->start_t3211 = 0;
	mm->state = GSM48_MM_ST_WAIT_RR_CONN_LUPD;
	s = status();
	assert(s.signal == 4 && s.update == L23_UPDATE_FAILED);
	/* Another cell without a level yet: no bars from the old one. */
	mm->state = GSM48_MM_ST_MM_IDLE;
	cs->sel_arfcn = 43;
	assert(status().signal == 0);
	cs->rla_c_dbm = -90;
	assert(status().signal == 2);
	/* Registered: the failure is forgotten. */
	mm->substate = GSM48_MM_SST_NORMAL_SERVICE;
	s = status();
	assert((s.registration == L23_REGISTERED || s.registration == L23_ROAMING) &&
	       s.update == L23_UPDATE_NONE);
	mm->substate = GSM48_MM_SST_LOC_UPD_NEEDED;
	assert(status().update == L23_UPDATE_PENDING);
	/* Rejected: limited service. */
	mm->substate = GSM48_MM_SST_LIMITED_SERVICE;
	assert(status().update == L23_UPDATE_FAILED);
	/* Searching drops the kept level. */
	mm->substate = GSM48_MM_SST_PLMN_SEARCH;
	cs->selected = 0;
	assert(status().signal == 0);
	mm->state = GSM48_MM_ST_WAIT_RR_CONN_LUPD;
	mm->substate = GSM48_MM_SST_LOC_UPD_NEEDED;
	assert(status().signal == 0);
}

/* The cell monitor reads from another thread: it gets the copy of the app's last turn, whatever the
   app frees meanwhile. */
static void check_cell(void) {
	struct gsm322_cellsel *cs = &phone.cellsel;
	struct gsm322_neighbour *nb = calloc(1, sizeof(*nb));
	struct l23_cell cell;

	assert(nb && osmo_l23_cell(&cell) == -ENOTCONN);
	INIT_LLIST_HEAD(&cs->nb_list);
	nb->arfcn = 77;
	nb->state = GSM322_NB_RLA_C;
	nb->rla_c_dbm = -80;
	llist_add(&nb->entry, &cs->nb_list);
	cs->selected = 1;
	cs->sel_arfcn = 42;
	osmo_port_select_main(1);
	llist_del(&nb->entry);
	free(nb);
	cs->sel_arfcn = 43;
	assert(osmo_l23_cell(&cell) == 0);
	assert(cell.arfcn == 42 && cell.neigh_n == 1 && cell.neigh[0].arfcn == 77 &&
	       cell.neigh[0].level_dbm == -80);
	osmo_port_select_main(1);
	assert(osmo_l23_cell(&cell) == 0 && cell.arfcn == 43 && cell.neigh_n == 0);
	phone.started = false;
	osmo_port_select_main(1);
	assert(osmo_l23_cell(&cell) == -ENOTCONN);
	phone.started = true;
	cs->selected = 0;
	cs->sel_arfcn = 0;
}

int main(void) {
	struct gsm48_mmlayer *mm = &phone.mmlayer;
	llist_add(&phone.entity, &ms_list);
	phone.started = true;
	check_cell();
	phone.subscr.sim_valid = true;
	phone.subscr.ustate = GSM_SIM_U1_UPDATED;
	strcpy(phone.subscr.imsi, "001010000001000");
	phone.cellsel.sel_cgi.lai.plmn = (struct osmo_plmn_id){.mcc = 1, .mnc = 1};
	mm->state = GSM48_MM_ST_MM_IDLE;
	mm->substate = GSM48_MM_SST_NORMAL_SERVICE;
	phone.cellsel.selected = 1;
	assert(registration() == L23_REGISTERED && !strcmp(status().operator, "001-01"));
	/* A name is its network's: another network doesn't inherit it. */
	l23_names_received((const uint8_t[]){0x45, 2, 0x81, 0x41}, 4);
	assert(!strcmp(status().operator, "A"));
	phone.cellsel.sel_cgi.lai.plmn.mnc = 2;
	assert(!strcmp(status().operator, "001-02"));
	phone.cellsel.sel_cgi.lai.plmn.mnc = 1;
	phone.cellsel.selected = 0;
	check_paging();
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
	/* Dial, speak, hang up, then wait for the selected cell. A call
	 * does not discard the normal service confirmed before it. */
	static const int states[] = {
	        GSM48_MM_ST_WAIT_RR_CONN_MM_CON, GSM48_MM_ST_WAIT_OUT_MM_CONN,
	        GSM48_MM_ST_MM_CONN_ACTIVE, GSM48_MM_ST_WAIT_NETWORK_CMD,
	};
	for (size_t i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
		mm->state = states[i];
		struct l23_status s = status();
		assert(s.registration == L23_REGISTERED && s.update == L23_UPDATE_NONE);
		assert(s.operator[0] && strcmp(s.operator, "-"));
	}
	phone.subscr.lai.lac = 0;
	assert(registration() == L23_UNREGISTERED);
	phone.subscr.lai.lac = 1;
	mm->lupd_pending = 1;
	assert(registration() == L23_UNREGISTERED);
	mm->lupd_pending = 0;
	mm->start_t3211 = 1;
	assert(status().update == L23_UPDATE_FAILED);
	mm->start_t3211 = 0;
	mm->mr_substate = GSM48_MM_SST_LIMITED_SERVICE;
	assert(registration() == L23_UNREGISTERED);
	mm->mr_substate = GSM48_MM_SST_NORMAL_SERVICE;
	phone.subscr.lai.plmn.mnc = 2;
	assert(registration() == L23_ROAMING);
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
	check_camped();
	return 0;
}
