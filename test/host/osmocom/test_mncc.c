/* SPDX-License-Identifier: MIT */
/* The bearers of the calls that the phone makes and accepts. */
#include <assert.h>
#include <osmocom/core/logging.h>
#undef LOGP
#define LOGP(...) ((void)0)
#include "mnccms.c"

static struct osmocom_ms *phone;
static struct gsm_mncc last;
static unsigned count;

void l23_vty_ms_notify(struct osmocom_ms *ms, const char *fmt, ...) {
}

void mncc_set_cause(struct gsm_mncc *data, int loc, int val) {
	data->fields |= MNCC_F_CAUSE;
	data->cause.location = loc;
	data->cause.value = val;
}

int mncc_tx_to_cc(void *ms, int type, void *data) {
	last = *(struct gsm_mncc *)data;
	last.msg_type = type;
	count++;
	return 0;
}

static void start(void) {
	struct gsm_call *call, *next;

	llist_for_each_entry_safe(call, next, &call_list, entry)
		free_call(call);
	talloc_free(phone);
	phone = talloc_zero(NULL, struct osmocom_ms);
	phone->settings.full_v1 = phone->settings.full_v2 = 1;
	count = 0;
}

/* EMERGENCY SETUP names the codecs like any other SETUP. */
static void test_emergency(void) {
	start();
	assert(mncc_call(phone, "emerg", GSM_CALL_T_VOICE) == 0);
	assert(count == 1 && last.msg_type == MNCC_SETUP_REQ && last.emergency);
	assert(last.fields == MNCC_F_BEARER_CAP);
	assert(last.bearer_cap.transfer == GSM48_BCAP_ITCAP_SPEECH);
	assert(last.bearer_cap.speech_ver[0] == GSM48_BCAP_SV_EFR);
	assert(last.bearer_cap.speech_ver[1] == GSM48_BCAP_SV_FR && last.bearer_cap.speech_ver[2] == -1);
}

int main(void) {
	test_emergency();
	return 0;
}
