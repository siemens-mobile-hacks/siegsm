/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <osmocom/core/application.h>
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/osmocom_data.h>
#define mobile_prim_ntfy_mm_status count_mm_status
#define l23_vty_ms_notify ignore_notify
static int record_loci(struct osmocom_ms *ms);
static int record_rr(struct osmocom_ms *ms, struct msgb *msg);
#define gsm_subscr_write_loci record_loci
#define gsm48_rr_downmsg record_rr
#define SIEGSM_INPROC 1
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

static unsigned writes, completions;
static uint32_t stored;

static int record_loci(struct osmocom_ms *ms) {
	assert(ms->subscr.lai.lac == 1);
	stored = ms->subscr.tmsi;
	writes++;
	return 0;
}

static int record_rr(struct osmocom_ms *ms, struct msgb *msg) {
	struct gsm48_rr_hdr *rr = (void *)msg->data;
	struct gsm48_hdr *mm = (void *)(msg->data + sizeof(*rr));
	assert(rr->msg_type == GSM48_RR_DATA_REQ && !rr->sapi);
	assert(mm->msg_type == GSM48_MT_MM_TMSI_REALL_COMPL);
	assert(writes == 1 && stored == ms->subscr.tmsi);
	completions++;
	msgb_free(msg);
	return 0;
}

static void check_location_accept(const uint8_t *identity, size_t len, uint32_t expected) {
	const uint8_t header[] = {5, 2, 0, 0xf1, 0x10, 0, 1};
	struct msgb *msg = msgb_alloc(64, "location accept");
	msg->l3h = msgb_put(msg, sizeof(header));
	memcpy(msg->l3h, header, sizeof(header));
	if (len)
		memcpy(msgb_put(msg, len), identity, len);
	phone.subscr.tmsi = 0x12345678;
	phone.mmlayer.state = GSM48_MM_ST_LOC_UPD_INIT;
	transitions = writes = completions = 0;
	assert(gsm48_mm_rx_loc_upd_acc(&phone, msg) == 0);
	assert(writes == 1 && stored == expected);
	assert(completions == (len != 0));
	osmo_timer_del(&phone.mmlayer.t3240);
	msgb_free(msgb_dequeue(&phone.plmn.event_queue));
	msgb_free(msg);
}

void osmo_l23_sim_detached(void) {}
bool osmo_l23_gprs_updates_mm(struct osmocom_ms *ms, bool periodic) { return false; }
bool osmo_l23_gprs_detaches_mm(struct osmocom_ms *ms) { return false; }

static unsigned time_len;
static uint8_t time_ies[16];

void osmo_l23_time_rx(const uint8_t *ies, size_t len) {
	assert(len <= sizeof(time_ies));
	memcpy(time_ies, ies, len);
	time_len = len;
}

static void check_information(void) {
	const uint8_t info[] = {5, 0x32, 0x46, 0x40, 0x49, 1, 1};
	struct msgb *msg = msgb_alloc(64, "mm information");
	msg->l3h = msgb_put(msg, sizeof(info));
	memcpy(msg->l3h, info, sizeof(info));
	assert(gsm48_mm_rx_info(&phone, msg) == 0);
	assert(time_len == 5 && !memcmp(time_ies, info + 2, 5));
	msgb_free(msg);
}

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
	phone.settings.no_lupd = 0;
	const uint8_t tmsi[] = {0x17, 5, 0xf4, 1, 2, 3, 4};
	const uint8_t imsi[] = {0x17, 8, 9, 0x10, 0x10, 0, 0, 0, 0, 0x10};
	check_location_accept(NULL, 0, 0x12345678);
	check_location_accept(tmsi, sizeof(tmsi), 0x01020304);
	check_location_accept(imsi, sizeof(imsi), GSM_RESERVED_TMSI);
	check_information();
	return 0;
}
