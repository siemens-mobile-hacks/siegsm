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

static void offer(int transfer) {
	struct gsm_mncc setup = {.callref = 0x80000001, .fields = MNCC_F_BEARER_CAP};

	setup.bearer_cap.coding = GSM48_BCAP_CODING_GSM_STD;
	setup.bearer_cap.mode = GSM48_BCAP_TMOD_CIRCUIT;
	setup.bearer_cap.transfer = transfer;
	setup.bearer_cap.speech_ver[0] = -1;
	/* 9.6 kbit/s in V.110 frames */
	setup.bearer_cap.data.sig_access = GSM48_BCAP_SA_I440_I450;
	if (transfer == GSM48_BCAP_ITCAP_UNR_DIG_INF)
		setup.bearer_cap.data.rate_adaption = GSM48_BCAP_RA_V110_X30;
	setup.bearer_cap.data.interm_rate = GSM48_BCAP_IR_16k;
	setup.bearer_cap.data.user_rate = GSM48_BCAP_UR_9600;
	setup.bearer_cap.data.transp = GSM48_BCAP_TR_TRANSP;
	start();
	mncc_recv_internal(phone, MNCC_SETUP_IND, &setup);
}

/* A data or fax call is refused with cause 88 and never confirmed. */
static void test_data_call(void) {
	static const uint8_t data[] = {GSM48_BCAP_ITCAP_UNR_DIG_INF, GSM48_BCAP_ITCAP_3k1_AUDIO,
	                               GSM48_BCAP_ITCAP_FAX_G3};

	for (unsigned i = 0; i < ARRAY_SIZE(data); i++) {
		offer(data[i]);
		assert(count == 1 && last.msg_type == MNCC_REL_REQ);
		assert(last.cause.value == GSM48_CC_CAUSE_INCOMPAT_DEST);
	}
	offer(GSM48_BCAP_ITCAP_SPEECH);
	assert(count == 2 && last.msg_type == MNCC_ALERT_REQ);
}

int main(void) {
	test_data_call();
	test_emergency();
	return 0;
}
