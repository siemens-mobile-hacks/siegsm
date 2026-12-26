/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <osmocom/core/logging.h>
#undef LOGP
static char logged[256];
#define LOGP(ss, level, ...) snprintf(logged, sizeof(logged), __VA_ARGS__)
#include "subscriber.c"
#include "networks.c"

static size_t ecc_bytes;
void osmo_l23_call_set_sim_ecc(const uint8_t *records, size_t bytes) {
	assert(records || !bytes);
	ecc_bytes = bytes;
}

void sim_close(struct osmocom_ms *ms, uint32_t handle) {
	assert(0);
}

void l23_vty_ms_notify(struct osmocom_ms *ms, const char *fmt, ...) {
}

/* A card read from the start: the file asked for last, and what became of the card. */
static bool reading;
static uint16_t asked;
static int attached;

static int card_signal(unsigned int subsys, unsigned int signal, void *handler_data, void *signal_data) {
	attached = signal == S_L23_SUBSCR_SIM_ATTACHED ? 1 : -1;
	return 0;
}

/* Capture the actual SIM update queued by the subscriber. */
static uint8_t written[12];
static unsigned writes;
static bool pin_job;

struct msgb *gsm_sim_msgb_alloc(uint32_t handle, uint8_t job_type) {
	pin_job = !reading && job_type != SIM_JOB_UPDATE_BINARY;
	struct msgb *msg = msgb_alloc(sizeof(struct sim_hdr) + 32, "test-sim");
	assert(msg);
	memset(msgb_put(msg, sizeof(struct sim_hdr)), 0, sizeof(struct sim_hdr));
	return msg;
}

void sim_job(struct osmocom_ms *ms, struct msgb *msg) {
	const struct sim_hdr *h = (const void *)msg->data;
	if (reading) {
		asked = h->file;
		msgb_free(msg);
		return;
	}
	if (pin_job) {
		assert(!strcmp((const char *)msg->data + sizeof(*h), "87654321"));
		msgb_free(msg);
		return;
	}
	assert(h->path[0] == 0x7f20 && h->file == 0x6f7b);
	assert(msgb_length(msg) == sizeof(*h) + sizeof(written));
	memcpy(written, msg->data + sizeof(*h), sizeof(written));
	writes++;
	msgb_free(msg);
}

static void check_record(unsigned index, unsigned mcc, unsigned mnc, bool three) {
	struct osmo_plmn_id decoded;
	osmo_plmn_from_bcd(written + index * 3, &decoded);
	assert(decoded.mcc == mcc && decoded.mnc == mnc && decoded.mnc_3_digits == three);
}

static uint8_t imsi[] = {8, 0x09, 0x10, 0x10, 0, 0, 0, 0, 0};

static void insert(struct osmocom_ms *ms, uint16_t missing) {
	static const uint8_t loci[] = {1, 2, 3, 4, 0x00, 0xf1, 0x10, 0, 7, 0xff, 0};
	struct gsm_subscriber *sub = &ms->subscr;
	memset(sub, 0, sizeof(*sub));
	sub->ms = ms;
	sub->sim_valid = true;
	sub->gprs.ptmsi = GSM_RESERVED_TMSI;
	INIT_LLIST_HEAD(&sub->plmn_na);
	INIT_LLIST_HEAD(&sub->plmn_list);
	attached = 0;
	assert(!gsm_subscr_insert_simcard(ms));
	for (unsigned i = 0; !attached && i < 32; i++) {
		struct msgb *msg = msgb_alloc(128, "test-sim");
		struct sim_hdr *h = (void *)msgb_put(msg, sizeof(*h));
		memset(h, 0, sizeof(*h));
		const uint8_t *data = asked == 0x6f07 ? imsi : loci;
		size_t len = asked == 0x6f07 ? sizeof(imsi) : asked == 0x6f7e ? sizeof(loci) : 0;
		if (asked == missing || !len) {
			h->job_type = SIM_JOB_ERROR;
			*msgb_put(msg, 1) = SIM_CAUSE_REQUEST_ERROR;
		} else {
			memcpy(msgb_put(msg, len), data, len);
		}
		subscr_sim_query_cb(ms, msg);
	}
}

/* As the stock, only a card without its IMSI is refused. No optional file is there either, so
 * EF-LOCIGPRS is missing each time. */
static void missing_files(struct osmocom_ms *ms) {
	static const uint16_t files[] = {0x6f53, 0x2fe2, 0x6f7e};
	struct gsm_subscriber *sub = &ms->subscr;
	osmo_signal_register_handler(SS_L23_SUBSCR, card_signal, NULL);
	reading = true;
	for (unsigned i = 0; i < 3; i++) {
		insert(ms, files[i]);
		assert(attached == 1 && sub->sim_valid && !strcmp(sub->imsi, "001010000000000"));
		assert(sub->plmn_valid == (files[i] != 0x6f7e));
		assert(!sub->gprs.rai_valid && sub->gprs.ptmsi == GSM_RESERVED_TMSI && !sub->gprs.rai.lac);
	}
	insert(ms, 0x6f07);
	assert(attached == -1 && !sub->sim_valid && asked == 0x6f07);
}

/* The stock takes any length octet of EF-IMSI (EL71 A0CEBB3A, A0CE96EC). */
static void imsi_file(struct osmocom_ms *ms, const uint8_t file[9], const char *digits) {
	memcpy(imsi, file, sizeof(imsi));
	insert(ms, 0);
	assert(attached == (digits ? 1 : -1) && !!ms->subscr.sim_valid == !!digits);
	assert(!digits || !strcmp(ms->subscr.imsi, digits));
}

static void imsi_lengths(struct osmocom_ms *ms) {
	imsi_file(ms, (const uint8_t[]){7, 0x29, 0x26, 0x10, 0x21, 0x43, 0x65, 0x87, 0xff}, "2620112345678");
	imsi_file(ms, (const uint8_t[]){0x20, 0x29, 0x26, 0x10, 0x21, 0x43, 0x65, 0x87, 0x09}, "262011234567890");
	imsi_file(ms, (const uint8_t[]){0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, NULL);
	imsi_file(ms, (const uint8_t[]){0, 0x29, 0x26, 0x10, 0x21, 0x43, 0x65, 0x87, 0x09}, NULL);
	imsi_file(ms, (const uint8_t[]){8, 0x09, 0x10, 0x10, 0, 0, 0, 0, 0}, "001010000000000");
}

/* EF-FPLMN could not be read: the file keeps its networks, the phone still knows the new one. */
static void unread_fplmn(struct osmocom_ms *ms) {
	struct osmo_plmn_id refused = {.mcc = 262, .mnc = 3};
	unsigned before = writes;

	insert(ms, 0x6f7b);
	reading = false;
	assert(!gsm_subscr_add_forbidden_plmn(&ms->subscr, &refused, 11));
	assert(writes == before && gsm_subscr_is_forbidden_plmn(&ms->subscr, &refused));
	reading = true;
}

static void key_answer(struct osmocom_ms *ms, uint8_t type, size_t n) {
	struct msgb *msg = msgb_alloc(128, "test-sim");
	struct sim_hdr *h = (void *)msgb_put(msg, sizeof(*h));

	memset(h, 0, sizeof(*h));
	h->job_type = type;
	memset(msgb_put(msg, n), 0x55, n);
	subscr_sim_key_cb(ms, msg);
}

/* A key and its number belong together (EL71 A0E36BAE). */
static void key_number(struct osmocom_ms *ms) {
	static const uint8_t rand[16], old[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	struct gsm_subscriber *sub = &ms->subscr;
	void *ctx = talloc_named_const(NULL, 0, "messages");

	msgb_talloc_ctx_init(ctx, 0);
	memcpy(sub->key, old, sizeof(old));
	sub->key_seq = 1;
	size_t blocks = talloc_total_blocks(ctx);
	assert(!gsm_subscr_generate_kc_simcard(ms, 5, rand, 0) && sub->key_seq == 1);
	key_answer(ms, SIM_JOB_ERROR, 1);
	assert(sub->key_seq == 1 && !memcmp(sub->key, old, sizeof(old)));
	key_answer(ms, SIM_JOB_OK, 11);
	assert(sub->key_seq == 1 && !memcmp(sub->key, old, sizeof(old)));
	assert(talloc_total_blocks(ctx) == blocks);
	key_answer(ms, SIM_JOB_OK, 12);
	assert(sub->key_seq == 5 && sub->key[0] == 0x55 && sub->key[7] == 0x55);
}

static void locigprs(struct osmocom_ms *ms) {
	uint8_t file[14] = {0xc1, 2, 3, 4, 0xab, 0xcd, 0xef, 0x62, 0xf2, 0x10, 0x12, 0x34, 5, 0};
	struct gsm_subscriber *sub = &ms->subscr;
	assert(sizeof(struct gsm1111_ef_locigprs) == sizeof(file));
	assert(!subscr_sim_locigprs(ms, file, sizeof(file)));
	assert(sub->gprs.ptmsi == 0xc1020304 && sub->gprs.ptmsi_sig == 0xabcdef);
	assert(sub->gprs.rai.lac == 0x1234 && sub->gprs.rai.rac == 5);
	memset(file + 4, 0xff, 3);
	assert(!subscr_sim_locigprs(ms, file, sizeof(file)));
	assert(sub->gprs.ptmsi_sig == GSM_RESERVED_TMSI);
	assert(subscr_sim_locigprs(ms, file, sizeof(file) - 1) < 0);
}

int main(int argc, char **argv) {
	struct osmocom_ms *ms = talloc_zero(NULL, struct osmocom_ms);
	assert(ms);
	struct gsm_subscriber *sub = &ms->subscr;
	sub->ms = ms;
	sub->sim_type = GSM_SIM_TYPE_L1PHY;
	sub->sim_valid = true;
	strcpy(sub->imsi, "001010000000000");
	INIT_LLIST_HEAD(&sub->plmn_na);
	INIT_LLIST_HEAD(&sub->plmn_list);
	const uint8_t original[] = {0x62, 0xf2, 0x10, 0xff, 0xff, 0xff, 0x13, 0x00, 0x62, 0x00, 0xf1, 0x10};
	uint8_t data[sizeof(original)];
	memcpy(data, original, sizeof(data));
	assert(!subscr_sim_plmnsel(ms, data, sizeof(data)));
	assert(!memcmp(data, original, sizeof(data)));
	assert(llist_count(&sub->plmn_list) == 3);
	struct gsm_sub_plmn_list *pref = llist_first_entry(&sub->plmn_list, struct gsm_sub_plmn_list, entry);
	assert(pref->plmn.mcc == 262 && pref->plmn.mnc == 1 && !pref->plmn.mnc_3_digits);
	pref = llist_entry(pref->entry.next, struct gsm_sub_plmn_list, entry);
	assert(pref->plmn.mcc == 310 && pref->plmn.mnc == 260 && pref->plmn.mnc_3_digits);
	uint8_t user[] = {0x62, 0xf2, 0x10, 0x80, 0x00, 0x13, 0x00, 0x62, 0x00, 0x80};
	uint8_t operator[] = {0x00, 0xf1, 0x10, 0, 0};
	assert(!subscr_sim_plmn_act(ms, user, sizeof(user)));
	assert(!subscr_sim_plmn_act(ms, operator, sizeof(operator)));
	assert(!subscr_sim_plmnsel(ms, data, sizeof(data)));
	assert(llist_count(&sub->plmn_list) == 2);
	pref = llist_first_entry(&sub->plmn_list, struct gsm_sub_plmn_list, entry);
	assert(pref->plmn.mcc == 310 && pref->plmn.mnc == 260);
	pref = llist_entry(pref->entry.next, struct gsm_sub_plmn_list, entry);
	assert(pref->plmn.mcc == 1 && pref->plmn.mnc == 1);
	sub->sim_state = PLMN_LEGACY;
	assert(!subscr_sim_plmn_act(ms, user, 5));
	assert(!subscr_sim_plmnsel(ms, data, sizeof(data)));
	assert(llist_empty(&sub->plmn_list));
	assert(!subscr_sim_fplmn(ms, data, sizeof(data)));
	assert(!memcmp(data, original, sizeof(data)));
	assert(llist_count(&sub->plmn_na) == 2);
	struct osmo_plmn_id home = {.mcc = 1, .mnc = 1};
	struct osmo_plmn_id us = {.mcc = 310, .mnc = 26};
	struct osmo_plmn_id de = {.mcc = 262, .mnc = 1};
	assert(!gsm_subscr_is_forbidden_plmn(sub, &home));
	assert(gsm_subscr_is_forbidden_plmn(sub, &us));
	assert(gsm_subscr_is_forbidden_plmn(sub, &de));
	assert(gsm_match_mnc(310, 26, false, "310260000000000"));
	assert(!gsm_match_mnc(316, 26, false, "316261000000000"));
	assert(gsm_match_mnc(317, 26, false, "317261000000000"));
	assert(!siegsm_plmn_match(&us, &(struct osmo_plmn_id){.mcc=310, .mnc=261, .mnc_3_digits=true}));
	assert(siegsm_plmn_match(&de, &(struct osmo_plmn_id){.mcc=262, .mnc=11, .mnc_3_digits=true}));
	assert(gsm_subscr_add_forbidden_plmn(sub, &home, 11) < 0);
	assert(writes == 1 && !gsm_subscr_is_forbidden_plmn(sub, &home));
	check_record(2, 262, 1, false);
	check_record(3, 310, 260, true);
	writes = 0;
	assert(!gsm_subscr_add_forbidden_plmn(sub, &de, 11));
	assert(writes == 1 && llist_count(&sub->plmn_na) == 2);
	for (unsigned i = 0; i < 6; i++)
		assert(written[i] == 0xff);
	check_record(2, 310, 260, true);
	check_record(3, 262, 1, false);
	for (unsigned i = 1; i <= 12; i++) {
		struct osmo_plmn_id visited = {.mcc = 234, .mnc = i};
		assert(!gsm_subscr_add_forbidden_plmn(sub, &visited, 11));
	}
	assert(llist_count(&sub->plmn_na) == 12 && writes == 13);
	assert(!gsm_subscr_is_forbidden_plmn(sub, &de));
	for (unsigned i = 0; i < 4; i++)
		check_record(i, 234, i + 9, false);
	gsm_subscr_del_forbidden_plmn(sub, &(struct osmo_plmn_id){.mcc = 234, .mnc = 10});
	assert(llist_count(&sub->plmn_na) == 11 && writes == 14);
	check_record(0, 234, 8, false);
	check_record(1, 234, 9, false);
	check_record(2, 234, 11, false);
	check_record(3, 234, 12, false);
	assert(!subscr_sim_fplmn(ms, written, sizeof(written)));
	assert(llist_count(&sub->plmn_na) == 4 && writes == 14);
	assert(!subscr_sim_ecc(ms, data, sizeof(data)));
	assert(ecc_bytes == sizeof(data));
	sub->sim_pin_required = true;
	for (int mode = -1; mode <= 99; mode = mode == 2 ? 99 : mode + 1) {
		logged[0] = '\0';
		assert(!gsm_subscr_sim_pin_simcard(ms, "87654321", "1234", mode));
		assert(logged[0] && !strpbrk(logged, "0123456789"));
	}
	assert(!gsm_subscr_exit(ms));
	assert(!ecc_bytes);
	sub->sim_valid = false;
	assert(!subscr_sim_ecc(ms, data, sizeof(data)));
	assert(!ecc_bytes);
	missing_files(ms);
	void (*const tests[])(struct osmocom_ms *) = {imsi_lengths, unread_fplmn, key_number, locigprs};
	for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++)
		if (argc < 2 || i == strtoul(argv[1], NULL, 0))
			tests[i](ms);
	talloc_free(ms);
	return 0;
}
