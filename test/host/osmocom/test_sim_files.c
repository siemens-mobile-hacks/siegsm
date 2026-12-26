/* SPDX-License-Identifier: MIT */
/* The SIM's further files through the real subscriber.c, the phone's sim.c, l23_files.c and
 * l23_fdn.c: a card with fixed dialling on is read and registers, and only its numbers pass. */
#include "file_card.h"

#include <errno.h>
#include <stdio.h>

#include <l1ctl_proto.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/select.h>
#undef LOGP
#define LOGP(...) ((void)0)
#include "subscriber.c"
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/sim.h>
#include <siegsm/l23/osmo_l23_fdn.h>
#include <siegsm/l23/osmo_l23_sim.h>
#include <siegsm/l23/osmo_l23_sms.h>
#include <siegsm/l23/osmo_l23_waiting.h>

#include "l23_files.h"

struct llist_head ms_list;
struct l23_global_config l23_cfg;
void osmo_l23_call_set_sim_ecc(const uint8_t *r, size_t n) { (void)r; (void)n; }
void l23_vty_ms_notify(struct osmocom_ms *ms, const char *f, ...) { (void)ms; (void)f; }
int sap_open(struct osmocom_ms *ms) { (void)ms; abort(); }
int sap_close(struct osmocom_ms *ms) { (void)ms; abort(); }
int sap_send_apdu(struct osmocom_ms *ms, uint8_t *a, uint16_t n) { (void)ms; (void)a; (void)n; abort(); }
void osmo_l23_sim_sms_size(uint32_t h, unsigned b, unsigned s) { (void)h; (void)b; (void)s; }
int osmo_l23_sim_sms_updating(uint32_t h, unsigned r) { (void)h; (void)r; return 0; }

static struct osmocom_ms *ms;
static uint8_t queued[300];
static size_t queued_len;
static int attached;

int l1ctl_tx_sim_req(struct osmocom_ms *m, uint8_t *data, uint16_t n) {
	assert(m == ms && !queued_len && n <= sizeof(queued));
	memcpy(queued, data, n);
	queued_len = n;
	return 0;
}

static int on_attach(unsigned s, unsigned sig, void *h, void *d) {
	(void)s; (void)h; (void)d;
	attached += sig == S_L23_SUBSCR_SIM_ATTACHED;
	return 0;
}

/* Up to n commands, or until nothing is left to do. */
static void run(unsigned n) {
	for (int idle = 0; idle < 3 && n;) {
		osmo_select_main(1);
		gsm_sim_job_dequeue(ms);
		if (!queued_len) {
			idle++;
			continue;
		}
		idle = 0;
		n--;
		struct msgb *m = msgb_alloc(400, "conf");
		size_t len = card_answer(queued, queued_len, m->data);
		msgb_put(m, len);
		queued_len = 0;
		sim_apdu_resp(ms, m);
	}
}

static const uint8_t imsi[] = {8, 0x09, 0x10, 0x10, 0x32, 0x54, 0x76, 0x98, 0x10};
static const uint8_t loci[] = {1, 2, 3, 4, 0, 0xf1, 0x10, 0, 7, 0, 0};
static const uint8_t phase2 = 2, phase1 = 0;
static const uint8_t sst_fdn[] = {0xff, 0xff, 0xff}, sst_plain[] = {0xcf, 0xff};
static uint8_t adn[2][16], fdn[8][16], ext2[2][13];

static void number(uint8_t rec[16], const char *digits, uint8_t ton, uint8_t ext) {
	memset(rec, 0xff, 16);
	memcpy(rec, "Ab", 2);
	size_t n = strlen(digits), kept = n < 20 ? n : 20;
	rec[2] = (uint8_t)(1 + (kept + 1) / 2);
	rec[3] = (uint8_t)(0x81 | ton << 4);
	for (size_t i = 0; i < kept; i++) {
		int d = digits[i] == '*' ? 10 : digits[i] == '#' ? 11 : digits[i] == '?' ? 13 : digits[i] - '0';
		rec[4 + i / 2] = (uint8_t)(i % 2 ? (rec[4 + i / 2] & 0x0f) | d << 4 : 0xf0 | d);
	}
	rec[15] = ext;
}

/* MM's part of a removal is its end: the subscriber is no longer valid. */
static void take_out(void) {
	if (!ms->subscr.sim_valid)
		return;
	gsm_subscr_remove(ms);
	ms->subscr.sim_valid = false;
}

static void insert(unsigned commands) {
	take_out();
	attached = 0;
	card.dir = 0;
	card.rehabilitated = 0;
	card.silent = 0;
	card.no_rehabilitation = false;
	gsm_subscr_insert(ms);
	run(commands);
}

static void begin(void) {
	memset(&card, 0, sizeof(card));
	card_put(0x7f20, 0x6f07, 0, imsi, sizeof(imsi));
	card_put(0x7f20, 0x6f7e, 0, loci, sizeof(loci));
	card_put(0x7f20, 0x6fae, 0, &phase2, 1);
	card_put(0x7f20, 0x6f38, 0, sst_fdn, sizeof(sst_fdn));
	card_put(0x7f10, 0x6f3a, 16, adn, sizeof(adn));
	card_put(0x7f10, 0x6f3b, 16, fdn, sizeof(fdn));
}

static void fixed(void) {
	card_file(0x6f3a)->invalid = card_file(0x6f07)->invalid = card_file(0x6f7e)->invalid = true;
}

static void the_list(void) {
	memset(fdn, 0xff, sizeof(fdn));
	number(fdn[0], "49301234", 1, 0xff);
	number(fdn[1], "030555", 0, 0xff);
	number(fdn[2], "*100#", 0, 0xff);
	number(fdn[3], "0800??77", 2, 0xff);
	number(fdn[4], "11112222333344445555", 0, 2);
	memset(fdn[6], 0x00, 16);      /* no length: not "everything" */
	fdn[7][14 - 12] = 30;           /* a length beyond the record */
}

static void calls(void) {
	begin();
	/* Off: anything goes. */
	insert(-1u);
	assert(attached == 1 && osmo_l23_fdn_state() == 0 && !osmo_l23_fdn_check("5551234"));

	/* The service isn't there, or not for a phase 1 card: an invalidated phone book means nothing. */
	card_file(0x6f3a)->invalid = true;
	card_put(0x7f20, 0x6f38, 0, sst_plain, sizeof(sst_plain));
	insert(-1u);
	assert(!osmo_l23_fdn_state());
	card_put(0x7f20, 0x6f38, 0, sst_fdn, sizeof(sst_fdn));
	card_put(0x7f20, 0x6fae, 0, &phase1, 1);
	insert(-1u);
	assert(!osmo_l23_fdn_state());
	card_put(0x7f20, 0x6fae, 0, &phase2, 1);

	/* On: the IMSI and the location come back, and the list decides. */
	the_list();
	memset(ext2, 0xff, sizeof(ext2));
	memcpy(ext2[1], (uint8_t[]){2, 2, 0x66, 0xf7}, 4);
	fixed();
	insert(-1u);
	assert(attached == 1 && !strcmp(ms->subscr.imsi, "001012345678901") && ms->subscr.lai.lac == 7);
	assert(card.rehabilitated == 2 && osmo_l23_fdn_state() == 1);
	static const char *const yes[] = {"+49301234", "+493012345", "030555", "0305551", "030 555 99",
	                                  "*100#", "08001277", "0800997788"};
	static const char *const no[] = {"49301234", "+4930123", "0049301234", "+030555", "03055", "", "+", "*101#",
	                                 "*100", "0800127", "08001278", "5551234", "112#", " "};
	for (unsigned i = 0; i < sizeof(yes) / sizeof(*yes); i++)
		assert(!osmo_l23_fdn_check(yes[i]));
	for (unsigned i = 0; i < sizeof(no) / sizeof(*no); i++)
		assert(osmo_l23_fdn_check(no[i]) == -EACCES);
	/* The end of the long one can't be read: it allows nothing. */
	assert(osmo_l23_fdn_check("11112222333344445555667") == -EACCES);
	card_put(0x7f10, 0x6f4b, 13, ext2, sizeof(ext2));
	fixed();
	insert(-1u);
	assert(!osmo_l23_fdn_check("11112222333344445555667"));
	assert(osmo_l23_fdn_check("11112222333344445555") == -EACCES);
	assert(osmo_l23_fdn_check("11112222333344445555668") == -EACCES);
}

/* Whatever the card doesn't tell refuses. */
static void unknown(void) {
	begin();
	the_list();
	fixed();
	for (unsigned n = 1; n < 200; n++) {
		fixed();
		insert(n);
		int state = osmo_l23_fdn_state(), ret = osmo_l23_fdn_check("5551234");
		assert(state == 1 ? ret == -EACCES || ret == -EAGAIN : state == -1 && ret == -EAGAIN);
		run(-1u);
		assert(osmo_l23_fdn_check("5551234") == -EACCES && !osmo_l23_fdn_check("030555"));
	}
	take_out();
	assert(osmo_l23_fdn_state() == -1 && osmo_l23_fdn_check("030555") == -EAGAIN);

	static const uint16_t files[] = {0x6fae, 0x6f38, 0x6f3b};
	for (unsigned i = 0; i < 3; i++) {
		fixed();
		card.silent = files[i];
		take_out();
		gsm_subscr_insert(ms);
		run(-1u);
		assert(ms->subscr.sim_valid && osmo_l23_fdn_check("030555") == -EAGAIN);
	}
	/* No list at all. */
	fixed();
	card_file(0x6f3b)->dir = 0x7f21;
	insert(-1u);
	assert(osmo_l23_fdn_state() == 1 && osmo_l23_fdn_check("030555") == -EACCES);
	/* The card keeps its IMSI for itself: no endless loop. */
	fixed();
	card.no_rehabilitation = true;
	take_out();
	gsm_subscr_insert(ms);
	run(-1u);
	assert(!ms->subscr.sim_valid || !ms->subscr.imsi[0]);
}

/* EF-SMSS keeps the reference, EF-SMSP the validity period. */
static void messages(void) {
	static const uint8_t sst[] = {0xff, 0x3f, 0xff, 0x0f}, sst_none[] = {0x3f, 0x3f};
	static uint8_t smss[2] = {41, 0xfe}, smsp[2][30];

	begin();
	memset(smsp, 0xff, sizeof(smsp));
	smsp[0][2] = 0xed; /* TP-VP present */
	smsp[0][29] = 0xa7;
	card_put(0x7f20, 0x6f38, 0, sst, sizeof(sst));
	insert(-1u);
	assert(osmo_l23_sms_last_reference() == -1 && osmo_l23_sms_validity() == 0xff);
	card_put(0x7f10, 0x6f43, 0, smss, sizeof(smss));
	card_put(0x7f10, 0x6f42, 30, smsp, sizeof(smsp));
	insert(-1u);
	assert(osmo_l23_sms_last_reference() == 41 && osmo_l23_sms_validity() == 0xa7);
	card.updates = 0;
	l23_sms_reference_used(42);
	run(-1u);
	assert(osmo_l23_sms_last_reference() == 42 && card.updates == 1 && card.updated == 0x6f43);
	assert(card.written_n == 2 && card.written[0] == 42 && card.written[1] == 0xfe);
	/* A record too short, a period not present, a card without the service. */
	smsp[0][2] = 0xff;
	insert(-1u);
	assert(osmo_l23_sms_validity() == 0xff);
	card_put(0x7f10, 0x6f42, 27, smsp, 27);
	card_put(0x7f10, 0x6f43, 0, smss, 1);
	insert(-1u);
	assert(osmo_l23_sms_validity() == 0xff && osmo_l23_sms_last_reference() == -1);
	card_put(0x7f10, 0x6f43, 0, smss, 2);
	card_put(0x7f20, 0x6f38, 0, sst_none, sizeof(sst_none));
	insert(-1u);
	card.updates = 0;
	l23_sms_reference_used(7);
	run(-1u);
	assert(osmo_l23_sms_last_reference() == -1 && !card.updates);
}

static unsigned told;
static uint8_t told_count[4];

static void on_waiting(const uint8_t count[4]) {
	told++;
	memcpy(told_count, count, 4);
}

static void waiting(void) {
	static uint8_t mwis[2][5] = {{0x05, 3, 9, 0, 0}}, flags[2] = {0x5a, 0x55};

	osmo_l23_waiting_callback(on_waiting);
	begin();
	insert(-1u);
	osmo_l23_waiting_keep((uint8_t[]){1, 0, 0, 0});
	card.updates = 0;
	run(-1u);
	assert(!told && !card.updates); /* the card keeps nothing */

	card_put(0x7f20, 0x6f11, 0, flags, sizeof(flags));
	insert(-1u);
	assert(told == 1 && !memcmp(told_count, "\xff\0\0\0", 4));
	osmo_l23_waiting_keep((uint8_t[]){0, 1, 0, 0});
	run(-1u);
	assert(card.updates == 1 && card.updated == 0x6f11 && !memcmp(card.written, "\x55\x55", 2));

	card_put(0x7f20, 0x6fca, 5, mwis, sizeof(mwis));
	insert(-1u);
	assert(told == 2 && !memcmp(told_count, "\3\0\xff\0", 4));
	card.updates = 0;
	/* Written once: the count of a kind that is off is cleared. */
	osmo_l23_waiting_keep(told_count);
	osmo_l23_waiting_keep(told_count);
	run(-1u);
	assert(card.updates == 1 && !memcmp(card.written, "\5\3\0\0\0", 5));
	card.updates = 0;
	osmo_l23_waiting_keep((uint8_t[]){0xff, 0, 2, 0});
	run(-1u);
	assert(card.updates == 1 && card.updated == 0x6fca && card.updated_record == 1);
	assert(card.written_n == 5 && !memcmp(card.written, "\x05\0\0\2\0", 5));

	/* Records too short, or never written. */
	card_put(0x7f20, 0x6fca, 4, mwis, 4);
	card_put(0x7f20, 0x6f11, 0, "\xff", 1);
	insert(-1u);
	assert(told == 2);
}

int main(void) {
	struct log_info log = {0};

	osmo_init_logging2(NULL, &log);
	INIT_LLIST_HEAD(&ms_list);
	ms = talloc_zero(NULL, struct osmocom_ms);
	ms->started = true;
	gsm_sim_init(ms);
	gsm_subscr_init(ms);
	ms->settings.sim_type = GSM_SIM_TYPE_L1PHY;
	llist_add(&ms->entity, &ms_list);
	osmo_signal_register_handler(SS_L23_SUBSCR, on_attach, NULL);
	l23_files_init();
	calls();
	unknown();
	messages();
	waiting();
	return 0;
}
