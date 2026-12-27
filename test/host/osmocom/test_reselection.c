/* SPDX-License-Identifier: MIT */
/* Use the phone's private allocator and ranking code. */
#undef NDEBUG
#include <assert.h>
#include "gsm322.c"

struct gsm322_neighbour *test_neighbour(struct gsm322_cellsel *cs, uint16_t arfcn) {
	struct gsm322_neighbour *nb = gsm322_nb_alloc(cs, arfcn);
	assert(nb);
	return nb;
}

void test_reselection(struct osmocom_ms *ms, struct gsm322_neighbour *nb) {
	struct gsm322_cellsel *cs = &ms->cellsel;
	struct gsm48_sysinfo *s = cs->list[arfcn2index(nb->arfcn)].sysinfo;
	struct tracked_neighbour *track = (struct tracked_neighbour *)nb;
	assert(reselection_wins(2) == 12 && reselection_wins(3) == 8);
	assert(reselection_wins(5) == 5 && reselection_wins(9) == 4);
	assert(reselection_wins(0) == 8);
	assert(calculate_c2(20, 0, 0, 1, 4, 19, 0, 7) == 28 - 255);
	assert(calculate_c2(20, 0, 0, 1, 4, 20, 0, 7) == 28);
	assert(calculate_c2(20, 0, 0, 1, 4, 0, 31, 7) == 12);
	assert(calculate_c2(20, 1, 0, 1, 4, 0, 0, 7) == 28);
	monitor_neighbour(nb, true, 100);
	monitor_neighbour(nb, true, 119);
	assert(monitored_age(nb, 119) == 19);
	assert(monitored_age(nb, 730) == 620);
	monitor_neighbour(nb, false, 740);
	monitor_neighbour(nb, true, 800);
	assert(monitored_age(nb, 800) == 0);
	assert(monitored_age(nb, 790) == 0);
	ms->settings.class_dcs = 1;
	ms->subscr.acc_class = 1;
	cs->sel_si.pag_mf_periods = 9;
	cs->sel_si.cell_resel_hyst_db = 6;
	cs->c12_valid = 1;
	cs->c2 = 10;
	nb->state = GSM322_NB_SYSINFO;
	nb->rla_c_dbm = -80;
	s->rxlev_acc_min_db = -80;
	s->ms_txpwr_max_cch = 0;
	assert(!gsm322_nb_check(ms, 0));
	assert(nb->c1 == 0 && !nb->suitable_allowable);
	s->rxlev_acc_min_db = -100;
	s->lai.lac = 2;
	for (unsigned i = 0; i < 3; i++) {
		monitor_neighbour(nb, true, time(NULL));
		assert(!gsm322_nb_check(ms, 0));
		assert(nb->crh == 6 && track->wins == i + 1);
		assert(!gsm322_nb_check(ms, 0));
		assert(track->wins == i + 1);
	}
	monitor_neighbour(nb, false, time(NULL));
	assert(!track->wins);
	for (unsigned i = 0; i < 4; i++) {
		monitor_neighbour(nb, true, time(NULL));
		assert(gsm322_nb_check(ms, 0) == (i == 3));
	}
	cs->c2 = nb->c2 - nb->crh;
	monitor_neighbour(nb, true, time(NULL));
	assert(!gsm322_nb_check(ms, 0) && !track->wins);
	struct gsm322_neighbour *low = test_neighbour(cs, nb->arfcn + 1);
	low->suitable_allowable = 1;
	low->prio_low = 1;
	low->c2 = 90;
	assert(nb->suitable_allowable);
	gsm322_nb_scan(ms);
	assert(cs->arfcn == nb->arfcn && nb->checked_for_resel && !low->checked_for_resel);
}

void test_measure_again(struct osmocom_ms *ms) {
	struct gsm322_cellsel *cs = &ms->cellsel;

	gsm322_nb_start(ms, 0);
	assert(cs->nb_meas_set && !gsm322_nb_start(ms, 0));
	gsm322_unselect_cell(cs);
	cs->selected = 1;
	assert(gsm322_nb_start(ms, 0));
}

void test_lone_cell(struct osmocom_ms *ms) {
	struct gsm322_cellsel *cs = &ms->cellsel;

	cs->arfcn = cs->sel_arfcn;
	cs->rla_c_dbm = -128;
	for (unsigned i = 0; i < 2 * RLA_C_NUM; i++)
		gsm322_meas(ms, 30); /* the neighbour's samples are missing */
	assert(cs->rla_c_dbm == -128);
	gsm322_nb_start(ms, 0); /* its system information names none: the neighbour goes */
	assert(llist_empty(&cs->nb_list));
	cs->rxlev_sum_dbm = cs->rxlev_count = 0;
	for (unsigned i = 0; i < RLA_C_NUM; i++) {
		assert(cs->rla_c_dbm == -128);
		gsm322_meas(ms, 30);
	}
	assert(cs->rla_c_dbm == -79 && !cs->rxlev_count); /* its rounding is towards 0 */
}
