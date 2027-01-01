/* SPDX-License-Identifier: MIT */
/* Use the phone's private allocator and ranking code. */
#undef NDEBUG
#include <assert.h>
#include <time.h>

static time_t wall = 1800000000;
time_t wall_time(time_t *t) {
	if (t)
		*t = wall;
	return wall;
}
#define time wall_time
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
		monitor_neighbour(nb, true, cell_time());
		assert(!gsm322_nb_check(ms, 0));
		assert(nb->crh == 6 && track->wins == i + 1);
		assert(!gsm322_nb_check(ms, 0));
		assert(track->wins == i + 1);
	}
	monitor_neighbour(nb, false, cell_time());
	assert(!track->wins);
	for (unsigned i = 0; i < 4; i++) {
		monitor_neighbour(nb, true, cell_time());
		assert(gsm322_nb_check(ms, 0) == (i == 3));
	}
	/* Not at once after the last change, whatever the clock is set to. */
	struct timespec *up = osmo_clock_override_gettimespec(CLOCK_MONOTONIC);
	osmo_clock_override_enable(CLOCK_MONOTONIC, true);
	for (int set = -86400; set <= 86400; set += 86400) {
		cs->resel_when = cell_time();
		wall += set;
		up->tv_sec += GSM58_RESEL_THRESHOLD;
		monitor_neighbour(nb, true, cell_time());
		assert(!gsm322_nb_check(ms, 0));
		up->tv_sec++;
		monitor_neighbour(nb, true, cell_time());
		assert(gsm322_nb_check(ms, 0));
	}
	osmo_clock_override_enable(CLOCK_MONOTONIC, false);
	cs->resel_when = 0;
	cs->c2 = nb->c2 - nb->crh;
	monitor_neighbour(nb, true, cell_time());
	assert(!gsm322_nb_check(ms, 0) && !track->wins);
	struct gsm322_neighbour *low = test_neighbour(cs, nb->arfcn + 1);
	low->suitable_allowable = 1;
	low->prio_low = 1;
	low->c2 = 90;
	assert(nb->suitable_allowable);
	gsm322_nb_scan(ms);
	assert(cs->arfcn == nb->arfcn && nb->checked_for_resel && !low->checked_for_resel);
}

/* A neighbour that was read, or not found, is due again after the same time when the clock is set
 * meanwhile, also right after the phone's start. */
void test_clock_set(struct osmocom_ms *ms, struct gsm322_neighbour *nb, bool read, int set) {
	struct gsm322_cellsel *cs = &ms->cellsel;
	struct timespec *up = osmo_clock_override_gettimespec(CLOCK_MONOTONIC);

	osmo_clock_override_enable(CLOCK_MONOTONIC, true);
	up->tv_sec = 5;
	ms->settings.min_rxlev_dbm = -100;
	nb->rla_c_dbm = -80;
	cs->neighbour = nb;
	gsm322_nb_read(cs, read);
	assert(!cs->neighbour);
	cs->sync_pending = 0;
	wall += set;
	up->tv_sec += (read ? GSM58_READ_AGAIN : GSM58_TRY_AGAIN) - 1;
	gsm322_nb_trigger_event(cs, -1);
	assert(!cs->neighbour);
	up->tv_sec++;
	gsm322_nb_trigger_event(cs, -1);
	assert(cs->neighbour == nb);
	osmo_clock_override_enable(CLOCK_MONOTONIC, false);
}

time_t test_cell_time(void) {
	return cell_time();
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
