/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <osmocom/core/application.h>
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/osmocom_data.h>
#define mobile_prim_ntfy_mm_status count_mm_status
#define l23_vty_ms_notify ignore_notify
#include "gsm48_mm.c"

void *l23_ctx;
int (*l23_app_start)(void), (*l23_app_work)(void), (*l23_app_exit)(void);
LLIST_HEAD(ms_list);
char *config_dir;
int quit;
struct l23_global_config l23_cfg;

static struct osmocom_ms phone;
static unsigned transitions;

void mobile_prim_ntfy_mm_status(struct osmocom_ms *ms, int state, int subs, int old_subs) {
	assert(++transitions == 1);
}

void l23_vty_ms_notify(struct osmocom_ms *ms, const char *fmt, ...) {}

int main(void) {
	struct gsm48_mmlayer *mm = &phone.mmlayer;
	struct gsm322_cellsel *cs = &phone.cellsel;
	struct gsm_subscriber *sim = &phone.subscr;
	mm->ms = &phone;
	sim->ms = &phone;
	sim->sim_valid = 1;
	strcpy(sim->imsi, "001010000000001");
	sim->acc_class = 1;
	INIT_LLIST_HEAD(&sim->plmn_na);
	INIT_LLIST_HEAD(&phone.plmn.event_queue);
	INIT_LLIST_HEAD(&phone.plmn.forbidden_la);
	INIT_LLIST_HEAD(&mm->mm_conn);
	osmo_init_logging2(NULL, &log_info);
	cs->state = GSM322_C3_CAMPED_NORMALLY;
	cs->selected = 1;
	cs->sel_cgi.lai.plmn.mcc = 1;
	phone.settings.no_lupd = 1;
	for (int mnc = 1; mnc <= 2; mnc++) {
		transitions = 0;
		cs->sel_cgi.lai.plmn.mnc = mnc;
		mm->state = GSM48_MM_ST_MM_IDLE;
		mm->substate = GSM48_MM_SST_LOC_UPD_NEEDED;
		mm->lupd_pending = mm->lupd_retry = mm->lupd_periodic = 1;
		osmo_timer_schedule(&mm->t3212, 30, 0);
		assert(gsm48_mm_loc_upd(&phone, NULL) == 0);
		assert(transitions == 1);
		assert(mm->state == GSM48_MM_ST_MM_IDLE && mm->substate == GSM48_MM_SST_LIMITED_SERVICE);
		assert(!mm->lupd_pending && !mm->lupd_retry && !mm->lupd_periodic);
		assert(!osmo_timer_pending(&mm->t3212));
		assert(llist_empty(&sim->plmn_na));
		assert(llist_empty(&phone.plmn.event_queue));
	}
	return 0;
}
