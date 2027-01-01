/* SPDX-License-Identifier: MIT */
/* Network selection (TS 23.122) from its events to the cell, over a band of a few simulated cells. */
#include <assert.h>
#include <string.h>
#include <osmocom/core/application.h>
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/osmocom_data.h>
struct osmocom_ms;
static int scan(struct osmocom_ms *ms, uint16_t from, uint16_t to);
static int tune(struct osmocom_ms *ms, uint16_t arfcn);
static int mm_event(struct osmocom_ms *ms, struct msgb *msg);
#define l1ctl_tx_pm_req_range test_scan
#define l1ctl_tx_fbsb_req test_tune
#define l1ctl_tx_reset_req test_reset
#define l1ctl_tx_neigh_pm_req test_neighbours
#define gsm48_mmevent_msg mm_event
#define l23_vty_ms_notify ignore_notify
#include "gsm322.c"
#include <errno.h>
#include <stdio.h>
#include <unistd.h>
#include <osmocom/core/timer.h>
#include <siegsm/l23/osmo_l23_channels.h>
#include <siegsm/l23/osmo_l23_network.h>
#include "l23_network.h"

void *l23_ctx;
int (*l23_app_start)(void), (*l23_app_work)(void), (*l23_app_exit)(void);
LLIST_HEAD(ms_list);
char *config_dir = "/nonexistent";
int quit;
struct l23_global_config l23_cfg;
int test_scan(struct osmocom_ms *ms, uint16_t from, uint16_t to) { return scan(ms, from, to); }
int test_tune(struct osmocom_ms *ms, uint16_t arfcn, uint8_t flags, uint16_t timeout,
              uint8_t sync_info_idx, uint8_t ccch_mode, uint8_t rxlev) {
	return tune(ms, arfcn);
}
int test_reset(struct osmocom_ms *ms, uint8_t type) { return 0; }
int test_neighbours(struct osmocom_ms *ms, int num, uint16_t *arfcn) { return 0; }
void ignore_notify(struct osmocom_ms *ms, const char *fmt, ...) {}

static struct osmocom_ms *phone;
static struct gsm322_cellsel *cs;
static struct gsm322_plmn *plmn;
static struct gsm_subscriber *sim;

/* DCS 1800 channels: no band flags. */
#define CHANNELS 9
#define FIRST 600
static struct air {
	uint8_t level;
	uint16_t mcc, mnc, lac;
	uint8_t ncc;
	bool no_calls_back; /* call re-establishment not allowed */
} air[CHANNELS];

static unsigned scan_from, scan_to; /* channel indices, 0 without a scan */
static int tuned;
static unsigned scans;
static unsigned first_from, first_to; /* of the first scan */
static int mm_last;
static unsigned mm_no_cell;
static int tried[16];
static unsigned tries; /* cells whose system information was read in the search */

static int scan(struct osmocom_ms *ms, uint16_t from, uint16_t to) {
	assert(from >= FIRST && to >= from && to < FIRST + CHANNELS);
	scan_from = from;
	scan_to = to;
	if (!scans++) {
		first_from = from;
		first_to = to;
	}
	return 0;
}

static int tune(struct osmocom_ms *ms, uint16_t arfcn) {
	tuned = arfcn;
	return 0;
}

static int mm_event(struct osmocom_ms *ms, struct msgb *msg) {
	mm_last = ((struct gsm48_mm_event *)msg->data)->msg_type;
	mm_no_cell += mm_last == GSM48_MM_EVENT_NO_CELL_FOUND;
	msgb_free(msg);
	return 0;
}

/* Until the phone waits for a timer, MM or the serving cell. */
static void run(void) {
	for (unsigned step = 0; step < 200; step++) {
		if (gsm322_plmn_dequeue(phone) | gsm322_cs_dequeue(phone))
			continue;
		if (scan_from) {
			for (unsigned i = scan_from; i <= scan_to; i++) {
				cs->list[i].flags |= GSM322_CS_FLAG_POWER;
				cs->list[i].rxlev = air[i - FIRST].level;
				if (air[i - FIRST].level)
					cs->list[i].flags |= GSM322_CS_FLAG_SIGNAL;
			}
			scan_from = 0;
			cs->powerscan = 0;
			gsm322_cs_powerscan(phone);
			continue;
		}
		if (tuned) {
			struct air *cell = &air[tuned - FIRST];

			tuned = 0;
			cs->sync_pending = 0;
			if (cs->state == GSM322_C3_CAMPED_NORMALLY || cs->state == GSM322_C7_CAMPED_ANY_CELL)
				continue;
			assert(cell->level);
			if (tries < ARRAY_SIZE(tried))
				tried[tries++] = cs->arfcn;
			cs->si->si1 = cs->si->si2 = cs->si->si3 = 1;
			cs->si->bsic = cell->ncc << 3;
			cs->si->reest_denied = cell->no_calls_back;
			cs->si->rxlev_acc_min_db = -110;
			cs->si->lai.plmn = (struct osmo_plmn_id){.mcc = cell->mcc, .mnc = cell->mnc};
			cs->si->lai.lac = cell->lac;
			gsm322_cs_store(phone);
			continue;
		}
		return;
	}
	assert(!"the search doesn't end");
}

static void event(int type) {
	struct msgb *msg = gsm322_msgb_alloc(type);

	gsm322_plmn_sendmsg(phone, msg);
	run();
}

static bool on(uint16_t mcc, uint16_t mnc) {
	return cs->state == GSM322_C3_CAMPED_NORMALLY && cs->sel_cgi.lai.plmn.mcc == mcc &&
	       cs->sel_cgi.lai.plmn.mnc == mnc;
}

/* Rounded up: some microseconds have passed already. */
static int left(struct osmo_timer_list *timer) {
	struct timeval rest;

	return osmo_timer_remaining(timer, NULL, &rest) ? 0 : (int)rest.tv_sec + (rest.tv_usec > 0);
}

static void fire(struct osmo_timer_list *timer) {
	assert(osmo_timer_pending(timer));
	osmo_timer_del(timer);
	timer->cb(timer->data);
	run();
}

/* A SIM of 001 01; its lists prefer the networks given. */
static void start(uint16_t last_mcc, uint16_t last_mnc) {
	if (phone) {
		gsm322_exit(phone);
		talloc_free(phone);
	}
	phone = talloc_zero(NULL, struct osmocom_ms);
	phone->name = "test";
	cs = &phone->cellsel;
	plmn = &phone->plmn;
	sim = &phone->subscr;
	sim->ms = phone;
	sim->sim_valid = 1;
	strcpy(sim->imsi, "001010000000001");
	sim->acc_class = 1;
	sim->t6m_hplmn = 2;
	sim->any_timeout = 30;
	INIT_LLIST_HEAD(&sim->plmn_na);
	INIT_LLIST_HEAD(&sim->plmn_list);
	INIT_LLIST_HEAD(&phone->mmlayer.mm_conn);
	if (last_mcc) {
		sim->plmn_valid = 1;
		sim->plmn = (struct osmo_plmn_id){.mcc = last_mcc, .mnc = last_mnc};
	}
	phone->settings.plmn_mode = PLMN_MODE_AUTO;
	phone->settings.class_dcs = 1;
	phone->settings.skip_max_per_band = 1;
	for (unsigned i = FIRST; i < FIRST + CHANNELS; i++)
		phone->settings.freq_map[i >> 3] |= 1 << (i & 7);
	memset(air, 0, sizeof(air));
	scan_from = 0;
	tuned = 0;
	scans = 0;
	mm_last = 0;
	gsm322_init(phone);
}

static void prefer(uint16_t mcc, uint16_t mnc) {
	struct gsm_sub_plmn_list *entry = talloc_zero(phone, struct gsm_sub_plmn_list);

	entry->plmn = (struct osmo_plmn_id){.mcc = mcc, .mnc = mnc};
	llist_add_tail(&entry->entry, &sim->plmn_list);
}

/* MM gives up: all networks are searched once more, and the last one is taken again. */
static void test_search_again(void) {
	start(1, 1);
	air[0] = (struct air){40, 1, 1, 5};
	event(GSM322_EVENT_SWITCH_ON);
	assert(on(1, 1) && scans == 1);
	event(GSM322_EVENT_REG_SUCCESS);
	air[1] = (struct air){50, 1, 1, 6};
	event(GSM322_EVENT_PLMN_SEARCH_START);
	assert(on(1, 1) && cs->sel_cgi.lai.lac == 6 && scans == 3);
	assert(plmn->state == GSM322_A3_TRYING_PLMN);

	/* Not away from a cell for emergency calls only. */
	cs->state = GSM322_C7_CAMPED_ANY_CELL;
	event(GSM322_EVENT_PLMN_SEARCH_START);
	assert(scans == 3);
}

static void test_pause(void) {
	start(1, 1);
	event(GSM322_EVENT_SWITCH_ON);
	assert(!mm_last && scans == 1);
	for (unsigned i = 0; i < 3; i++) {
		unsigned before = scans;

		assert(left(&cs->timer) == 30);
		fire(&cs->timer);
		assert(scans == before + 1);
	}

	/* A command of the user doesn't wait, and the pause is gone. */
	air[2] = (struct air){40, 1, 1, 5};
	fire(&cs->timer);
	assert(on(1, 1) || cs->state == GSM322_C7_CAMPED_ANY_CELL);
	assert(!osmo_timer_pending(&cs->timer));

	/* Without a SIM too. */
	start(0, 0);
	sim->sim_valid = 0;
	event(GSM322_EVENT_SWITCH_ON);
	event(GSM322_EVENT_SIM_REMOVE);
	assert(left(&cs->timer) == 30);
}

/* The user sets the clock back in a pause: the search comes in its time all the same. */
static int clock_moved;

int gettimeofday(struct timeval *restrict tv, void *restrict tz) {
	struct timespec now;

	(void)tz;
	clock_gettime(CLOCK_REALTIME, &now);
	*tv = (struct timeval){.tv_sec = now.tv_sec + clock_moved, .tv_usec = now.tv_nsec / 1000};
	return 0;
}

static void test_clock_set_in_pause(void) {
	start(1, 1);
	event(GSM322_EVENT_SWITCH_ON);
	assert(left(&cs->timer) == 30);
	clock_moved = -3600;
	assert(left(&cs->timer) == 30);
	clock_moved = 3600;
	assert(left(&cs->timer) == 30);
	clock_moved = 0;
}

/* The radio comes on again in a pause: layer 1 only reports that nothing is received. */
static void check_radio_on(void) {
	unsigned before = scans;

	assert(left(&cs->timer) == 30);
	gsm322_l1_signal(SS_L1CTL, S_L1CTL_LOSS_IND, NULL, phone);
	run();
	assert(scans == before + 1);
	assert(left(&cs->timer) == 30);
}

static void test_radio_on_in_pause(void) {
	start(1, 1);
	event(GSM322_EVENT_SWITCH_ON);
	check_radio_on();
	check_radio_on();

	/* After the user's search for networks. */
	phone->settings.plmn_mode = PLMN_MODE_MANUAL;
	plmn->state = GSM322_M3_NOT_ON_PLMN;
	event(GSM322_EVENT_PLMN_SEARCH_START);
	event(GSM322_EVENT_SEL_AUTO);
	check_radio_on();

	/* Without a SIM. */
	start(0, 0);
	sim->sim_valid = 0;
	event(GSM322_EVENT_SWITCH_ON);
	event(GSM322_EVENT_SIM_REMOVE);
	check_radio_on();

	/* A cell in reach meanwhile. */
	start(1, 1);
	event(GSM322_EVENT_SWITCH_ON);
	air[2] = (struct air){40, 1, 1, 5};
	gsm322_l1_signal(SS_L1CTL, S_L1CTL_LOSS_IND, NULL, phone);
	run();
	assert(cs->state == GSM322_C3_CAMPED_NORMALLY || cs->state == GSM322_C7_CAMPED_ANY_CELL);
}

/* The cell in service tells its neighbours. */
static void neighbours(uint16_t mcc, uint16_t mnc, uint16_t arfcn) {
	static struct gsm48_sysinfo si;

	memset(&si, 0, sizeof(si));
	si.lai.plmn = (struct osmo_plmn_id){.mcc = mcc, .mnc = mnc};
	si.freq[arfcn].mask = FREQ_TYPE_NCELL;
	cs->arfcn = cs->sel_arfcn = arfcn;
	cs->arfci = arfcn2index(arfcn);
	gsm322_store_ba_list(cs, &si);
}

static void test_channels(void) {
	uint8_t file[L23_CHANNELS_MAX], same[L23_CHANNELS_MAX];
	char dir[] = "/tmp/ba-XXXXXX", path[sizeof(dir) + 16];
	char *before = config_dir;

	assert(!osmo_l23_channels(file, sizeof(file)));
	start(1, 1);
	air[2] = (struct air){40, 1, 1, 5};
	event(GSM322_EVENT_SWITCH_ON);
	assert(on(1, 1) && first_from == FIRST && first_to == FIRST + CHANNELS - 1);
	neighbours(1, 1, FIRST + 2);
	size_t n = osmo_l23_channels(file, sizeof(file));
	assert(n == 14 + 170 && osmo_l23_channels_valid(file, n));
	assert(!osmo_l23_channels_valid(file, n - 1) && !osmo_l23_channels_valid(file, 14));
	assert(!osmo_l23_channels(same, n - 1));

	/* The next start looks there first, and everywhere when nothing is there any more. */
	assert(mkdtemp(dir));
	snprintf(path, sizeof(path), "%s/test.ba", dir);
	FILE *f = fopen(path, "wb");
	assert(f && fwrite(file, n, 1, f) == 1 && !fclose(f));
	config_dir = dir;
	start(1, 1);
	air[2] = (struct air){40, 1, 1, 5};
	event(GSM322_EVENT_SWITCH_ON);
	assert(on(1, 1) && scans == 1 && first_from == FIRST + 2 && first_to == FIRST + 2);
	start(1, 1);
	air[5] = (struct air){40, 1, 1, 5};
	event(GSM322_EVENT_SWITCH_ON);
	assert(on(1, 1) && first_from == FIRST + 2 && scans > 1);
	config_dir = before;
	assert(!unlink(path) && !rmdir(dir));

	/* The networks used last, the newest first. */
	for (unsigned i = 1; i <= 6; i++)
		neighbours(2, i, FIRST + i);
	n = osmo_l23_channels(file, sizeof(file));
	assert(n == sizeof(file) && file[14 + 2] == 0 && file[14 + 3] == 0x6f);
	assert(file[14 + 3 * 170 + 3] == 0x3f);
	neighbours(2, 4, FIRST + 4); /* known already */
	assert(osmo_l23_channels(same, sizeof(same)) == n && !memcmp(file, same, n));
}

static void test_refused_area(void) {
	struct osmo_location_area_id area = {.plmn = {.mcc = 1, .mnc = 1}, .lac = 5};

	start(0, 0);
	assert(left(&forbidden_la_timer) == 12 * 3600);
	gsm322_add_forbidden_la(phone, &area, 13);
	area.lac = 6;
	gsm322_add_forbidden_la(phone, &area, 12);
	assert(gsm322_is_forbidden_la(phone, &area));
	fire(&forbidden_la_timer);
	assert(!gsm322_is_forbidden_la(phone, &area) && llist_empty(&plmn->forbidden_la));
	assert(left(&forbidden_la_timer) == 12 * 3600);
	osmo_timer_del(&forbidden_la_timer);
	gsm322_c_sim_remove(phone, gsm322_msgb_alloc(GSM322_EVENT_SIM_REMOVE));
	assert(left(&forbidden_la_timer) == 12 * 3600);
	gsm322_exit(phone);
	assert(!osmo_timer_pending(&forbidden_la_timer));
	gsm322_init(phone);
}

static void test_better_network(void) {
	/* In the home country: the home network. */
	start(1, 2);
	air[0] = (struct air){40, 1, 2, 5};
	event(GSM322_EVENT_SWITCH_ON);
	event(GSM322_EVENT_REG_SUCCESS);
	assert(on(1, 2) && left(&plmn->timer) == 120);
	fire(&plmn->timer);
	assert(on(1, 2) && plmn->state == GSM322_A2_ON_PLMN && left(&plmn->timer) == 2 * 360);
	/* A channel that was silent in the last search. */
	air[3] = (struct air){20, 1, 1, 7};
	air[4] = (struct air){60, 1, 3, 7};
	fire(&plmn->timer);
	assert(on(1, 1));
	event(GSM322_EVENT_REG_SUCCESS);
	assert(!osmo_timer_pending(&plmn->timer));

	/* Abroad: the lists of the SIM, down to the present network. */
	start(262, 3);
	prefer(208, 1);
	prefer(262, 1);
	prefer(262, 2);
	prefer(262, 3);
	prefer(262, 4);
	sim->t6m_hplmn = 81;
	air[0] = (struct air){40, 262, 3, 5};
	air[1] = (struct air){60, 262, 4, 5};
	event(GSM322_EVENT_SWITCH_ON);
	event(GSM322_EVENT_REG_SUCCESS);
	assert(on(262, 3) && left(&plmn->timer) == 120);
	fire(&plmn->timer);
	assert(on(262, 3) && left(&plmn->timer) == 10 * 360);
	air[2] = (struct air){20, 262, 2, 5};
	fire(&plmn->timer);
	assert(on(262, 2));
	event(GSM322_EVENT_REG_SUCCESS);
	assert(left(&plmn->timer) == 10 * 360);

	/* The best one of the country, or the SIM asks for no search. */
	start(262, 1);
	prefer(262, 1);
	prefer(262, 2);
	air[0] = (struct air){40, 262, 1, 5};
	event(GSM322_EVENT_SWITCH_ON);
	event(GSM322_EVENT_REG_SUCCESS);
	assert(on(262, 1) && !osmo_timer_pending(&plmn->timer));
	start(1, 2);
	sim->t6m_hplmn = 0;
	air[0] = (struct air){40, 1, 2, 5};
	event(GSM322_EVENT_SWITCH_ON);
	event(GSM322_EVENT_REG_SUCCESS);
	assert(on(1, 2) && !osmo_timer_pending(&plmn->timer));
}

static void test_limited(void) {
	start(0, 0);
	event(GSM322_EVENT_SWITCH_ON);
	assert(plmn->state == GSM322_A4_WAIT_FOR_PLMN);
	assert(plmn->plmn.mcc == 1 && plmn->plmn.mnc == 1 && !plmn->plmn.mnc_3_digits);
	assert(gsm322_home_plmn("310260123456789").mnc == 260);
	air[0] = (struct air){30, 1, 1, 5};
	fire(&cs->timer);
	assert(on(1, 1));
}

static void test_equivalents(void) {
	static const struct osmo_plmn_id last = {.mcc = 262, .mnc = 3};
	/* 262 07 and 262 02, which the SIM forbids */
	static const uint8_t list[] = {0x62, 0xf2, 0x70, 0x62, 0xf2, 0x20};
	struct gsm_sub_plmn_na *refused;
	struct gsm322_plmn_list *entry;
	static const uint16_t order[] = {3, 7, 4, 5};
	unsigned i = 0;

	start(262, 3);
	prefer(262, 4);
	refused = talloc_zero(phone, struct gsm_sub_plmn_na);
	refused->plmn = (struct osmo_plmn_id){.mcc = 262, .mnc = 2};
	refused->cause = 11;
	llist_add_tail(&refused->entry, &sim->plmn_na);
	siegsm_set_equivalents(phone, &last, list, sizeof(list));
	air[0] = (struct air){60, 262, 5, 5};
	air[1] = (struct air){20, 262, 7, 5};
	air[2] = (struct air){30, 262, 4, 5};
	air[3] = (struct air){20, 262, 3, 5};
	event(GSM322_EVENT_SWITCH_ON);
	assert(cs->state == GSM322_C3_CAMPED_NORMALLY);

	event(GSM322_EVENT_PLMN_SEARCH_START);
	llist_for_each_entry(entry, &plmn->sorted_plmn, entry)
		assert(i < ARRAY_SIZE(order) && entry->plmn.mnc == order[i++]);
	assert(i == ARRAY_SIZE(order));

	assert(siegsm_same_network(&last, &(struct osmo_plmn_id){.mcc = 262, .mnc = 7}));
	assert(!siegsm_same_network(&last, &refused->plmn));

	/* A cell of the partner will do when the last network has none. */
	air[3].level = 0;
	event(GSM322_EVENT_SWITCH_OFF);
	cs->state = GSM322_C0_NULL;
	event(GSM322_EVENT_SWITCH_ON);
	assert(on(262, 7));
	siegsm_set_equivalents(phone, NULL, NULL, 0);
	event(GSM322_EVENT_SWITCH_OFF);
	cs->state = GSM322_C0_NULL;
	event(GSM322_EVENT_SWITCH_ON);
	assert(on(262, 4));
	/* It fails: the next one, not the same again. */
	event(GSM322_EVENT_REG_FAILED);
	assert(on(262, 7) || on(262, 5));
}

static void gsm322(int type, bool same_cell) {
	struct msgb *msg = gsm322_msgb_alloc(type);

	((struct gsm322_msg *)msg->data)->same_cell = same_cell;
	gsm322_c_event(phone, msg);
	msgb_free(msg);
	if (type == GSM322_EVENT_LEAVE_IDLE)
		tuned = cs->sync_pending = 0;
	run();
}

/* A random access without an answer: another cell, if a usable one is known. */
static void test_deaf_cell(void) {
	for (unsigned i = 0; i < 4; i++) {
		const bool limited = i & 1, other = i < 2;
		struct gsm322_neighbour *nb;

		start(1, 1);
		air[0] = (struct air){50, 1, 1, 5};
		air[1] = (struct air){40, 1, 1, 5};
		event(GSM322_EVENT_SWITCH_ON);
		assert(on(1, 1) && cs->sel_arfcn == FIRST);
		cs->list[FIRST].sysinfo->cell_id = 1;
		nb = gsm322_nb_alloc(cs, FIRST + 1);
		nb->suitable_allowable = other;
		if (limited)
			cs->state = GSM322_C7_CAMPED_ANY_CELL;
		/* An access that worked leaves the choice as it was, also after a failed one. */
		gsm322_access_failed();
		gsm322(GSM322_EVENT_LEAVE_IDLE, false);
		assert(cs->state == (limited ? GSM322_CONNECTED_MODE_2 : GSM322_CONNECTED_MODE_1));
		if (!limited) {
			gsm322(GSM322_EVENT_RET_IDLE, true);
			assert(cs->sel_arfcn == FIRST && cs->state == GSM322_C3_CAMPED_NORMALLY);
			gsm322(GSM322_EVENT_LEAVE_IDLE, false);
		}
		gsm322_access_failed();
		gsm322(GSM322_EVENT_RET_IDLE, true);
		if (other) {
			assert(cs->sel_arfcn == FIRST + 1 && cs->last_serving_valid);
			assert(cs->last_serving_arfcn == FIRST);
			assert(cell_time() - cs->resel_when < 5);
		} else {
			assert(cs->sel_arfcn == FIRST);
		}
	}
}

/* A call in cell 0 with these neighbours. */
static void call_in_first(unsigned neighbours) {
	struct gsm48_sysinfo *si;

	start(1, 1);
	air[0] = (struct air){50, 1, 1, 5};
	event(GSM322_EVENT_SWITCH_ON);
	gsm322(GSM322_EVENT_LEAVE_IDLE, false);
	si = cs->si;
	si->si5 = si->si6 = 1;
	si->nb_ncc_permitted_si6 = 1 << 2;
	for (unsigned i = 1; i <= neighbours; i++) {
		si->freq[FIRST + i].mask |= FREQ_TYPE_REP;
		air[i] = (struct air){.level = 10 + 5 * i, .mcc = 1, .mnc = 1, .lac = 5, .ncc = 2};
	}
	mm_no_cell = tries = 0;
}

static void link_lost(void) {
	gsm322_link_lost(phone);
	phone->mmlayer.state = GSM48_MM_ST_WAIT_REEST;
	gsm322(GSM322_EVENT_RET_IDLE, false);
}

static bool back_on(unsigned cell) {
	return cs->state == GSM322_C3_CAMPED_NORMALLY && cs->sel_arfcn == FIRST + cell && !mm_no_cell &&
	       mm_last == GSM48_MM_EVENT_CELL_SELECTED;
}

/* The cell for a call whose link was lost (TS 45.008, 6.7.2). */
static void test_reestablishment(void) {
	/* The strongest neighbour, or the serving cell, which its own list leaves out. */
	call_in_first(3);
	air[0].level = 0;
	link_lost();
	assert(back_on(3) && tries == 1);
	call_in_first(3);
	link_lost();
	assert(back_on(0) && tries == 1);

	/* No neighbour list. */
	call_in_first(0);
	link_lost();
	assert(back_on(0));

	/* A cell without call re-establishment, one of another country's network, another network. */
	call_in_first(3);
	air[0].no_calls_back = true;
	air[3].ncc = 5;
	air[2].mnc = 2;
	link_lost();
	assert(back_on(1) && tries == 4);
	/* The serving cell's NCC needs no permission. */
	call_in_first(1);
	air[0].ncc = 7;
	link_lost();
	assert(back_on(0));

	/* None: MM hears it once, and the search for service goes on. */
	call_in_first(2);
	for (unsigned i = 0; i <= 2; i++)
		air[i].no_calls_back = true;
	link_lost();
	assert(mm_no_cell == 1 && on(1, 1) && mm_last == GSM48_MM_EVENT_CELL_SELECTED);

	/* The seventh isn't tried. */
	call_in_first(8);
	for (unsigned i = 0; i <= 8; i++)
		air[i].no_calls_back = i != 1;
	air[0].level = 60;
	link_lost();
	assert(mm_no_cell == 1 && tried[5] == FIRST + 4 && on(1, 1));
	call_in_first(8);
	for (unsigned i = 0; i <= 8; i++)
		air[i].no_calls_back = i != 4;
	air[0].level = 60;
	link_lost();
	assert(back_on(4) && tries == 6);

	/* The user hung up: any cell of the network will do. */
	call_in_first(2);
	air[0].level = 0;
	air[2].no_calls_back = true;
	gsm322_link_lost(phone);
	phone->mmlayer.state = GSM48_MM_ST_MM_IDLE;
	gsm322(GSM322_EVENT_RET_IDLE, false);
	assert(back_on(2));

	/* A released call returns as before: only the neighbour list counts. */
	call_in_first(2);
	air[2].no_calls_back = true;
	air[2].ncc = 5;
	gsm322(GSM322_EVENT_RET_IDLE, false);
	assert(back_on(2) && tries == 1);
}

/* The same after packet accesses, from the camped cell. */
static void test_deaf_packet_cell(void) {
	for (unsigned i = 0; i < 4; i++) {
		const bool limited = i & 1, other = i < 2;
		struct gsm322_neighbour *nb;

		start(1, 1);
		air[0] = (struct air){50, 1, 1, 5};
		air[1] = (struct air){40, 1, 1, 5};
		event(GSM322_EVENT_SWITCH_ON);
		assert(on(1, 1) && cs->sel_arfcn == FIRST);
		nb = gsm322_nb_alloc(cs, FIRST + 1);
		nb->state = GSM322_NB_SYSINFO;
		nb->when = cell_time();
		nb->suitable_allowable = other;
		if (limited)
			cs->state = GSM322_C7_CAMPED_ANY_CELL;
		/* It reads a neighbour, or has to find its own cell again: not now. */
		cs->sync_pending = 1;
		gsm322_packet_access_failed(phone);
		assert(cs->selected && cs->sel_arfcn == FIRST);
		cs->sync_pending = 0;
		gsm322_packet_access_failed(phone);
		run();
		assert(cs->selected && cs->sel_arfcn == (other ? FIRST + 1 : FIRST));
		if (other)
			assert(cs->last_serving_valid && cs->last_serving_arfcn == FIRST);
		else
			assert(cs->state == (limited ? GSM322_C7_CAMPED_ANY_CELL : GSM322_C3_CAMPED_NORMALLY));
	}
	/* In a call the choice comes afterwards. */
	gsm322(GSM322_EVENT_LEAVE_IDLE, false);
	gsm322_packet_access_failed(phone);
	assert(!access_failed);
}

/* ---- the user's choice (port/inproc/l23_network.c) ---- */

static unsigned tells;
static struct l23_network_choice told;

static void changed(void) {
	tells++;
	osmo_l23_network_choice(&told);
}

/* The loop of the app for ms milliseconds, its timers included. */
static void loop(unsigned ms) {
	for (unsigned t = 0; t <= ms; t += 250) {
		osmo_select_main(1);
		run();
		osmo_l23_network_update();
		run();
		if (t < ms) {
			osmo_gettimeofday_override_add(0, 250000);
			osmo_clock_override_add(CLOCK_MONOTONIC, 0, 250000000);
		}
	}
}

/* On the home network, three others around, the last of them refuses the phone. */
static void at_home(void) {
	start(1, 1);
	if (llist_empty(&ms_list))
		llist_add_tail(&phone->entity, &ms_list);
	phone->rrlayer.state = GSM48_RR_ST_IDLE;
	phone->mmlayer.state = GSM48_MM_ST_MM_IDLE;
	osmo_l23_network_callback(changed);
	air[0] = (struct air){40, 1, 1, 5};
	air[1] = (struct air){60, 262, 2, 6};
	air[2] = (struct air){20, 262, 3, 7};
	event(GSM322_EVENT_SWITCH_ON);
	event(GSM322_EVENT_REG_SUCCESS);
	loop(0);
	assert(on(1, 1) && plmn->state == GSM322_A2_ON_PLMN);
	tells = 0;
}

static void gone(void) {
	llist_del(&phone->entity);
	INIT_LLIST_HEAD(&ms_list);
}

static bool automatic(void) {
	return phone->settings.plmn_mode == PLMN_MODE_AUTO && !told.manual;
}

static void search(void) {
	assert(osmo_l23_network_search() == 0);
	loop(1000);
	assert(told.state == L23_NETWORK_LIST);
}

static void test_choice(void) {
	struct l23_network n;

	at_home();
	air[3] = (struct air){60, 262, 2, 8}; /* another cell of the same */
	search();
	assert(told.found == 3 && !told.manual && tells == 2);
	assert(osmo_l23_network_get(0, &n) == 0 && n.mcc == 1 && n.mnc == 1 && !n.forbidden);
	assert(osmo_l23_network_get(1, &n) == 0 && n.mnc == 2 && n.signal == 4 && n.name[0]);
	assert(osmo_l23_network_get(2, &n) == 0 && n.mnc == 3 && n.signal == 2);
	assert(osmo_l23_network_get(3, &n) == -ENOENT);
	assert(cs->state == GSM322_C7_CAMPED_ANY_CELL); /* for emergency calls */

	assert(osmo_l23_network_choose(262, 3, false) == 0);
	loop(1000);
	assert(told.state == L23_NETWORK_TRYING && told.last.mnc == 3 && on(262, 3));
	event(GSM322_EVENT_REG_SUCCESS);
	loop(1000);
	assert(told.state == L23_NETWORK_CHOSEN && told.manual && on(262, 3));
	assert(phone->settings.plmn_mode == PLMN_MODE_MANUAL && plmn->state == GSM322_M2_ON_PLMN);

	/* Out of coverage: it stays the chosen one and is found again. */
	unsigned before = tells;
	air[2].level = 0;
	event(GSM322_EVENT_NO_CELL_FOUND);
	loop(1000);
	assert(plmn->state == GSM322_M3_NOT_ON_PLMN && tells == before);
	air[2].level = 30;
	loop(40000);
	assert(on(262, 3) && plmn->state == GSM322_M1_TRYING_RPLMN && tells == before);
	event(GSM322_EVENT_REG_SUCCESS);

	/* Another one that refuses the phone: back to the last choice */
	search();
	assert(osmo_l23_network_choose(262, 2, false) == 0);
	loop(500);
	gsm_subscr_add_forbidden_plmn(sim, &(struct osmo_plmn_id){.mcc = 262, .mnc = 2}, 11);
	event(GSM322_EVENT_ROAMING_NA);
	loop(1000);
	assert(told.state == L23_NETWORK_REFUSED && told.last.mnc == 2 && told.manual && on(262, 3));
	event(GSM322_EVENT_REG_SUCCESS);

	assert(osmo_l23_network_automatic() == 0);
	loop(500);
	assert(automatic() && told.state == L23_NETWORK_IDLE && cs->state == GSM322_C3_CAMPED_NORMALLY);
	event(GSM322_EVENT_REG_SUCCESS);
	assert(plmn->state == GSM322_A2_ON_PLMN);
	gone();
}

/* Each way out without a registration ends on the home network again. */
static void test_choice_fails(void) {
	enum { EMPTY, CANCELLED, IN_SEARCH, FORGOTTEN, AWAY, REFUSES, SILENT, ROUNDS };

	for (unsigned round = 0; round < ROUNDS; round++) {
		at_home();
		if (round == EMPTY)
			memset(air, 0, sizeof(air));
		if (round == IN_SEARCH) {
			assert(osmo_l23_network_search() == 0 && osmo_select_main(1) >= 0);
			gsm322_plmn_dequeue(phone);
			gsm322_cs_dequeue(phone);
			assert(cs->state == GSM322_PLMN_SEARCH);
			assert(osmo_l23_network_cancel() == 0);
			loop(500);
		} else if (round == EMPTY) {
			assert(osmo_l23_network_search() == 0);
			loop(1000);
			assert(told.state == L23_NETWORK_NONE && automatic());
			air[0] = (struct air){40, 1, 1, 5};
			loop(60000);
		} else {
			search();
		}
		if (round == CANCELLED)
			assert(osmo_l23_network_cancel() == 0);
		if (round == FORGOTTEN)
			loop(L23_NETWORK_LIST_S * 1000);
		if (round >= AWAY) {
			if (round == AWAY)
				air[1].level = 0;
			assert(osmo_l23_network_choose(262, 2, false) == 0);
			loop(500);
			if (round == REFUSES) {
				gsm_subscr_add_forbidden_plmn(sim, &plmn->plmn, 11);
				event(GSM322_EVENT_ROAMING_NA);
			}
			loop(round == SILENT ? 181000 : 1000);
			assert(told.state == (round == REFUSES ? L23_NETWORK_REFUSED : L23_NETWORK_NOT_FOUND));
			assert(told.last.mcc == 262 && told.last.mnc == 2);
		}
		loop(1000);
		assert(automatic() && on(1, 1));
		event(GSM322_EVENT_REG_SUCCESS);
		assert(plmn->state == GSM322_A2_ON_PLMN);
		gone();
	}
}

/* In a call or without a SIM nothing changes. */
static void test_choice_not_now(void) {
	at_home();
	struct gsm48_mm_conn conn = {.protocol = GSM48_PDISC_CC};
	llist_add(&conn.list, &phone->mmlayer.mm_conn);
	phone->rrlayer.state = GSM48_RR_ST_DEDICATED;
	assert(osmo_l23_network_search() == 0);
	loop(500);
	assert(told.state == L23_NETWORK_BUSY && automatic() && on(1, 1) && scans == 1);
	/* The call is over, its channel is released later: the search waits for that. */
	llist_del(&conn.list);
	assert(osmo_l23_network_search() == 0);
	loop(4000);
	assert(told.state == L23_NETWORK_SEARCHING && scans == 1);
	assert(osmo_l23_network_cancel() == 0);
	loop(500);
	assert(told.state == L23_NETWORK_IDLE && automatic());
	assert(osmo_l23_network_search() == 0);
	loop(14000);
	assert(told.state == L23_NETWORK_SEARCHING && scans == 1);
	loop(2000);
	assert(told.state == L23_NETWORK_BUSY && automatic() && scans == 1);
	assert(osmo_l23_network_search() == 0);
	loop(1000);
	phone->rrlayer.state = GSM48_RR_ST_IDLE;
	loop(20000);
	assert(told.state == L23_NETWORK_LIST && scans > 1);
	assert(osmo_l23_network_cancel() == 0);
	loop(1000);
	assert(told.state == L23_NETWORK_IDLE && automatic() && on(1, 1));
	sim->sim_valid = 0;
	assert(osmo_l23_network_search() == 0);
	loop(500);
	assert(told.state == L23_NETWORK_NO_SIM && automatic());
	assert(osmo_l23_network_choose(0, 1, false) == -EINVAL);
	assert(osmo_l23_network_search() == 0 && osmo_l23_network_cancel() == 0);
	loop(500);
	assert(told.state == L23_NETWORK_IDLE);
	gone();
}

/* A call keeps its cell, and the one that waits for its re-establishment keeps the search for one. */
static void test_choice_in_call(void) {
	enum { AUTOMATIC, FORGOTTEN, CANCELLED, SILENT, WAYS };

	for (unsigned i = 0; i < 4 * WAYS; i++) {
		const unsigned way = i % WAYS;
		const bool lost = i / WAYS & 1, stuck = i / WAYS & 2;
		struct gsm48_mm_conn conn = {.protocol = GSM48_PDISC_CC};

		at_home();
		if (way == SILENT) {
			assert(osmo_l23_network_choose(262, 2, false) == 0);
			loop(1000);
			assert(told.state == L23_NETWORK_TRYING && on(262, 2));
		} else {
			search();
		}
		if (way == AUTOMATIC) {
			assert(osmo_l23_network_choose(262, 3, false) == 0);
			loop(1000);
			event(GSM322_EVENT_REG_SUCCESS);
			loop(1000);
			assert(told.state == L23_NETWORK_CHOSEN && on(262, 3));
		}

		llist_add(&conn.list, &phone->mmlayer.mm_conn);
		gsm322(GSM322_EVENT_LEAVE_IDLE, false);
		phone->rrlayer.state = GSM48_RR_ST_DEDICATED;
		phone->mmlayer.state = GSM48_MM_ST_MM_CONN_ACTIVE;
		if (lost) { /* and the search for a cell has begun */
			phone->rrlayer.state = GSM48_RR_ST_IDLE;
			phone->mmlayer.state = GSM48_MM_ST_WAIT_REEST;
			gsm322_link_lost(phone);
			cs->state = cs->state == GSM322_CONNECTED_MODE_1 ? GSM322_C5_CHOOSE_CELL : GSM322_C9_CHOOSE_ANY_CELL;
		}
		const int state = cs->state;
		const unsigned scanned = scans;

		if (way == AUTOMATIC)
			assert(osmo_l23_network_automatic() == 0);
		if (way == CANCELLED)
			assert(osmo_l23_network_cancel() == 0);
		loop(200000);
		assert(cs->state == state && scans == scanned);
		assert(!told.manual && told.state == (way == SILENT ? L23_NETWORK_NOT_FOUND : L23_NETWORK_IDLE));
		assert(osmo_l23_network_search() == 0);
		loop(500);
		assert(told.state == L23_NETWORK_BUSY && !told.manual && cs->state == state && scans == scanned);

		/* The call is over. Its channel may still be there, for a while at most. */
		llist_del(&conn.list);
		phone->mmlayer.state = GSM48_MM_ST_WAIT_NETWORK_CMD;
		loop(4000);
		assert(cs->state == state && scans == scanned);
		if (stuck) {
			loop(12000);
		} else {
			phone->rrlayer.state = GSM48_RR_ST_IDLE;
			phone->mmlayer.state = GSM48_MM_ST_MM_IDLE;
			if (!lost)
				gsm322(GSM322_EVENT_RET_IDLE, false);
			loop(500);
		}
		/* The automatic choice starts with the last network the phone was registered on. */
		assert(automatic() && scans > scanned && (way == AUTOMATIC ? on(262, 3) : on(1, 1)));
		phone->rrlayer.state = GSM48_RR_ST_IDLE;
		phone->mmlayer.state = GSM48_MM_ST_MM_IDLE;
		event(GSM322_EVENT_REG_SUCCESS);
		assert(plmn->state == GSM322_A2_ON_PLMN);
		/* Nothing blocks the next search. */
		search();
		assert(osmo_l23_network_cancel() == 0);
		loop(1000);
		assert(automatic() && cs->state == GSM322_C3_CAMPED_NORMALLY);
		gone();
	}
}

/* A search asked for during the wait for the end of a call keeps the way back. */
static void test_choice_after_call(void) {
	struct gsm48_mm_conn conn = {.protocol = GSM48_PDISC_CC};

	at_home();
	search();
	assert(osmo_l23_network_choose(262, 3, false) == 0);
	loop(1000);
	event(GSM322_EVENT_REG_SUCCESS);
	loop(1000);
	llist_add(&conn.list, &phone->mmlayer.mm_conn);
	phone->rrlayer.state = GSM48_RR_ST_DEDICATED;
	assert(osmo_l23_network_automatic() == 0);
	loop(1000);
	llist_del(&conn.list);
	assert(osmo_l23_network_search() == 0);
	loop(1000);
	assert(told.state == L23_NETWORK_SEARCHING && !told.manual);
	phone->rrlayer.state = GSM48_RR_ST_IDLE;
	loop(1000);
	assert(told.state == L23_NETWORK_LIST && !told.manual);
	assert(osmo_l23_network_cancel() == 0);
	loop(1000);
	assert(automatic() && on(262, 3));
	gone();
}

/* A start with a chosen network that refuses the phone, or a SIM without a last network. */
static void test_choice_start(void) {
	for (unsigned fresh = 0; fresh < 2; fresh++) {
		at_home();
		sim->plmn_valid = !fresh;
		sim->plmn = (struct osmo_plmn_id){.mcc = 262, .mnc = 2};
		phone->settings.plmn_mode = PLMN_MODE_MANUAL;
		plmn->state = GSM322_M0_NULL;
		event(GSM322_EVENT_SWITCH_ON);
		if (!fresh) {
			assert(on(262, 2));
			gsm_subscr_add_forbidden_plmn(sim, &plmn->plmn, 11);
			sim->plmn_valid = 0;
			event(GSM322_EVENT_ROAMING_NA);
		}
		loop(1000);
		assert(automatic() && on(1, 1));
		assert(told.state == (fresh ? L23_NETWORK_IDLE : L23_NETWORK_REFUSED));
		gone();
	}
}

/* The packet side. */
static bool ready, network_order;
static unsigned left_channel;
bool osmo_l23_gprs_ready(const struct osmocom_ms *ms) { return ready; }
bool osmo_l23_gprs_cell_change_allowed(void) { return !network_order; }
void osmo_l23_gprs_leave_cell(struct osmocom_ms *ms) {
	assert(cs->selected);
	left_channel++;
	phone->grr_fi->state = GRR_ST_PACKET_IDLE;
}

/* Layer 1's reports of a second on the packet channel. */
static void second(int serving, int neighbour) {
	for (unsigned i = 0; i < RLA_C_NUM; i++) {
		struct osmobb_neigh_pm_ind pm = {.ms = phone, .band_arfcn = FIRST, .rx_lev = serving};

		gsm322_l1_signal(SS_L1CTL, S_L1CTL_NEIGH_PM_IND, NULL, &pm);
		pm.band_arfcn = FIRST + 1;
		pm.rx_lev = neighbour;
		gsm322_l1_signal(SS_L1CTL, S_L1CTL_NEIGH_PM_IND, NULL, &pm);
	}
	run();
}

static struct gsm322_neighbour *transfer(int state) {
	static struct osmo_fsm_inst grr;
	struct gsm48_sysinfo *si;
	struct gsm322_neighbour *nb;

	start(1, 1);
	air[0] = (struct air){50, 1, 1, 5};
	air[1] = (struct air){40, 1, 1, 5};
	event(GSM322_EVENT_SWITCH_ON);
	assert(on(1, 1) && cs->sel_arfcn == FIRST);
	cs->resel_when = 0;
	cs->sel_si.cell_resel_hyst_db = 6;
	nb = gsm322_nb_alloc(cs, FIRST + 1);
	nb->state = GSM322_NB_SYSINFO;
	nb->when = cell_time();
	si = cs->list[FIRST + 1].sysinfo;
	if (!si)
		si = cs->list[FIRST + 1].sysinfo = talloc_zero(phone, struct gsm48_sysinfo);
	si->si1 = si->si2 = si->si3 = 1;
	si->rxlev_acc_min_db = cs->sel_si.rxlev_acc_min_db;
	si->lai = cs->sel_cgi.lai;
	cs->sel_si.si3 = 1;
	grr.state = state;
	phone->grr_fi = &grr;
	ready = true;
	network_order = false;
	left_channel = 0;
	return nb;
}

/* TS 45.008 6.6.2 while blocks go: five seconds of a cell that is better by CELL_RESELECT_HYSTERESIS,
 * or of C1 below zero. */
static void test_transfer(void) {
	struct gsm322_neighbour *nb = transfer(GRR_ST_PACKET_TRANSFER);

	for (unsigned i = 0; i < 20; i++)
		second(30, 36);
	assert(cs->sel_arfcn == FIRST && nb->c12_valid && nb->crh == 6 && !tuned && !left_channel);
	for (unsigned i = 0; i < 4; i++)
		second(30, 37);
	second(30, 36); /* the five have to follow each other */
	for (unsigned i = 0; i < 4; i++)
		second(30, 37);
	assert(cs->selected && cs->sel_arfcn == FIRST && !left_channel);
	second(30, 37);
	assert(left_channel == 1 && on(1, 1) && cs->sel_arfcn == FIRST + 1);
	assert(cs->last_serving_valid && cs->last_serving_arfcn == FIRST);
	/* Not back at once. */
	assert(cell_time() - cs->resel_when < 5);

	/* An access is over soon, and a neighbour never read isn't read now. */
	transfer(GRR_ST_PACKET_ACCESS);
	for (unsigned i = 0; i < 20; i++)
		second(30, 60);
	assert(cs->sel_arfcn == FIRST && !left_channel);
	nb = transfer(GRR_ST_PACKET_TRANSFER);
	nb->state = GSM322_NB_NEW;
	for (unsigned i = 0; i < 20; i++)
		second(30, 60);
	assert(cs->sel_arfcn == FIRST && !cs->neighbour && !left_channel);

	/* The network moves the phone, but not out of a lost cell: that takes ten seconds then. */
	transfer(GRR_ST_PACKET_TRANSFER);
	network_order = true;
	for (unsigned i = 0; i < 20; i++)
		second(30, 60);
	assert(cs->sel_arfcn == FIRST && !left_channel);
	cs->sel_si.rxlev_acc_min_db = -80;
	for (unsigned i = 0; i < 10; i++)
		second(28, 60);
	second(30, 60);
	for (unsigned i = 0; i < 10; i++)
		second(28, 60);
	assert(cs->sel_arfcn == FIRST && !left_channel);
	second(28, 60);
	assert(left_channel == 1 && cs->sel_arfcn == FIRST + 1);

	/* No other cell either: the networks are searched. */
	nb = transfer(GRR_ST_PACKET_TRANSFER);
	cs->sel_si.rxlev_acc_min_db = -80;
	cs->list[FIRST + 1].sysinfo->cell_barr = 1;
	for (unsigned i = 0; i < 5; i++)
		second(20, 60);
	assert(!left_channel);
	unsigned before = scans;
	second(20, 60);
	assert(left_channel == 1 && scans > before);

	/* Idle, READY asks for the hysteresis inside the location area too. */
	nb = transfer(GRR_ST_PACKET_IDLE);
	second(30, 36);
	assert(nb->crh == 6);
	ready = false;
	second(30, 36);
	assert(nb->crh == 0);
	phone->grr_fi = NULL;
}

/* The BSICs layer 1 reads in the transfer's idle frames. */
static void test_transfer_bsic(void) {
	struct gsm322_neighbour *nb = transfer(GRR_ST_PACKET_TRANSFER);

	/* Another cell on the neighbour's carrier: its levels aren't those of the cell read before, and in
	 * idle it is read anew. */
	cs->list[FIRST + 1].sysinfo->bsic = 20;
	for (unsigned i = 0; i < 4; i++)
		second(30, 60);
	gsm322_neighbour_id(phone, FIRST + 1, 21);
	for (unsigned i = 0; i < 20; i++)
		second(30, 60);
	assert(cs->sel_arfcn == FIRST && !left_channel && nb->state == GSM322_NB_RLA_C && !cs->neighbour);

	/* The same cell, also after two searches in vain. */
	transfer(GRR_ST_PACKET_TRANSFER);
	cs->list[FIRST + 1].sysinfo->bsic = 20;
	gsm322_neighbour_id(phone, FIRST + 1, 20);
	gsm322_neighbour_id(phone, FIRST + 1, L23_BSIC_NONE);
	gsm322_neighbour_id(phone, FIRST + 1, L23_BSIC_NONE);
	for (unsigned i = 0; i < 4; i++)
		second(30, 60);
	assert(!left_channel);
	second(30, 60);
	assert(left_channel == 1 && cs->sel_arfcn == FIRST + 1);

	/* The third one takes it out until it is found again. What the last transfer found is forgotten. */
	nb = transfer(GRR_ST_PACKET_TRANSFER);
	cs->list[FIRST + 1].sysinfo->bsic = 20;
	for (unsigned i = 0; i < 3; i++)
		gsm322_neighbour_id(phone, FIRST + 1, L23_BSIC_NONE);
	for (unsigned i = 0; i < 20; i++)
		second(30, 60);
	assert(cs->sel_arfcn == FIRST && !left_channel && nb->state == GSM322_NB_SYSINFO);
	gsm322_neighbour_id(phone, FIRST + 1, 20);
	for (unsigned i = 0; i < 4; i++)
		second(30, 60);
	assert(!left_channel);
	second(30, 60);
	assert(left_channel == 1 && cs->sel_arfcn == FIRST + 1);

	/* Idle, the search's results don't count. */
	nb = transfer(GRR_ST_PACKET_IDLE);
	cs->list[FIRST + 1].sysinfo->bsic = 20;
	gsm322_neighbour_id(phone, FIRST + 1, 21);
	second(30, 31);
	assert(nb->state == GSM322_NB_SYSINFO && nb->c12_valid);
	phone->grr_fi = NULL;
}

int main(void) {
	osmo_init_logging2(NULL, &log_info);
	log_set_log_level(osmo_stderr_target, LOGL_FATAL);
	test_search_again();
	test_pause();
	test_radio_on_in_pause();
	test_clock_set_in_pause();
	test_channels();
	test_refused_area();
	test_better_network();
	test_limited();
	test_equivalents();
	test_deaf_cell();
	test_reestablishment();
	test_deaf_packet_cell();
	test_transfer();
	test_transfer_bsic();
	osmo_gettimeofday_override = true;
	osmo_clock_override_enable(CLOCK_MONOTONIC, true);
	osmo_l23_network_init();
	test_choice();
	test_choice_fails();
	test_choice_not_now();
	test_choice_in_call();
	test_choice_after_call();
	test_choice_start();
	return 0;
}
