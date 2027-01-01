/* SPDX-License-Identifier: MIT */
/* The SIM's further files through the real subscriber.c, the phone's sim.c, l23_files.c and
 * l23_fdn.c: a card with fixed dialling on is read and registers, and only its numbers pass. */
#include "file_card.h"

#include <errno.h>
#include <stdio.h>
#include <unistd.h>

#include <l1ctl_proto.h>
#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/select.h>
#include <osmocom/core/timer.h>
#undef LOGP
#define LOGP(...) ((void)0)
#include "subscriber.c"
#include <osmocom/bb/common/l23_app.h>
#include <osmocom/bb/common/sim.h>
#include <siegsm/l23/osmo_l23_fdn.h>
#include <siegsm/l23/osmo_l23_sim.h>
#include <siegsm/l23/osmo_l23_sms.h>
#include <siegsm/l23/osmo_l23_status.h>
#include <siegsm/l23/osmo_l23_waiting.h>

#include <siegsm/l1.h>
#include <siegsm/port/os.h>
#include <siegsm/siegsm.h>

#include "../../../src/events.h"
#include "../../../src/text.h"
#include "l23_files.h"
#include "l23_names.h"
#include "record.h"

struct llist_head ms_list;
static bool toolkit;
void toolkit_card(bool has) { toolkit = has; }
struct l23_global_config l23_cfg;
void osmo_l23_call_set_sim_ecc(const uint8_t *r, size_t n) { (void)r; (void)n; }
void l23_vty_ms_notify(struct osmocom_ms *ms, const char *f, ...) { (void)ms; (void)f; }
int sap_open(struct osmocom_ms *ms) { (void)ms; abort(); }
int sap_close(struct osmocom_ms *ms) { (void)ms; abort(); }
int sap_send_apdu(struct osmocom_ms *ms, uint8_t *a, uint16_t n) { (void)ms; (void)a; (void)n; abort(); }
void osmo_l23_sim_sms_size(uint32_t h, unsigned b, unsigned s) { (void)h; (void)b; (void)s; }
int osmo_l23_sim_sms_updating(uint32_t h, unsigned r) { (void)h; (void)r; return 0; }

static struct l23_fdn_change *change_queued;
int l23_sim_change_queue(struct l23_fdn_change *c) {
	assert(!change_queued);
	change_queued = c;
	return 0;
}
/* l1.c's part: what the card said to VERIFY CHV2. */
int l1_pin2_tries(void) { return (int)card.pin2_tries; }
enum siegsm_pin_result l1_pin2_verdict(uint8_t *tries) {
	*tries = card.pin2_open ? 0 : (uint8_t)card.pin2_tries;
	return card.pin2_open ? SIEGSM_PIN_OK : card.pin2_tries ? SIEGSM_PIN_WRONG : SIEGSM_PIN_BLOCKED;
}
static struct { int events, code, result, tries; } verdict;
void siegsm_event_code_result(enum l23_sim_code code, enum siegsm_pin_result result, uint8_t tries) {
	verdict.events++;
	verdict.code = (int)code;
	verdict.result = (int)result;
	verdict.tries = tries;
}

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

/* card.c's part: what goes to the card is recorded. */
static struct sim_info info;
static bool pin_given = true, radio_call;
static uint64_t now_us;
siegsm_irqstate_t siegsm_irq_save(void) { return 0; }
void siegsm_irq_restore(siegsm_irqstate_t s) { (void)s; }
uint64_t siegsm_time_us(void) { return now_us; }
void sim_info(struct sim_info *out) {
	sim_record_read(out);
	out->pin_open = pin_given;
}
int osmo_l23_call_status(struct l23_call *c) {
	*c = (struct l23_call){.state = radio_call ? L23_CALL_ACTIVE : L23_CALL_NONE};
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
		sim_record_exchange(queued, queued_len, m->data, (int)len, 0, 10);
		queued_len = 0;
		sim_apdu_resp(ms, m);
	}
}

static const uint8_t imsi[] = {8, 0x09, 0x10, 0x10, 0x32, 0x54, 0x76, 0x98, 0x10};
static const uint8_t loci[] = {1, 2, 3, 4, 0, 0xf1, 0x10, 0, 7, 0, 0};
static const uint8_t phase3 = 3, phase2 = 2, phase1 = 0;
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
	for (unsigned i = 0; i < card.n; i++)
		free(card.files[i].own);
	memset(&card, 0, sizeof(card));
	card.pin2_tries = 3;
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

	assert(!toolkit); /* phase 2, not 2+ */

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

/* Until the card has told, everything is refused. */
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

static void later(void) {
	osmo_gettimeofday_override_add(10, 0);
	run(-1u);
}

/* Reads the card with one file that fails, by its SELECT or its READ. */
static void failing(uint16_t file, bool select) {
	take_out();
	card.silent = select ? 0 : file;
	card.unreachable = select ? file : 0;
	card.bad_record = 0;
	gsm_subscr_insert(ms);
	run(-1u);
	assert(ms->subscr.sim_valid);
}

static void well(void) { card.silent = card.unreachable = card.bad_record = 0; }

/* Files that can't be read don't stop the others, nor the calls (stock-sim.md 2.24 to 2.26). */
static void unreadable(void) {
	static const uint8_t sst[] = {0xff, 0xff, 0xff};
	static uint8_t smss[2] = {41, 0xfe};
	static const uint16_t before[] = {0x6fae, 0x6f38, 0x6f3a};

	osmo_gettimeofday_override = true;
	begin();
	the_list();
	card_put(0x7f20, 0x6f38, 0, sst, sizeof(sst));
	card_put(0x7f10, 0x6f43, 0, smss, sizeof(smss));
	for (unsigned i = 0; i < 6; i++) {
		uint16_t file = before[i / 2];
		/* The phase, the service table or the status of EF-ADN fails, for good. */
		fixed();
		failing(file, i % 2);
		bool told = file == 0x6f3a && !(i % 2); /* the SELECT said that it is invalidated */
		assert(osmo_l23_sms_last_reference() == 41);
		assert(osmo_l23_fdn_state() == told && osmo_l23_fdn_check("5551234") == (told ? -EACCES : 0));
		for (unsigned n = 0; n < 5; n++) {
			unsigned commands = card.commands;
			later();
			assert(card.commands > commands);
			assert(osmo_l23_fdn_check("5551234") == (told ? -EACCES : 0));
			assert(!told || !osmo_l23_fdn_check("030555"));
		}
		unsigned commands = card.commands;
		later();
		assert(card.commands == commands); /* given up */

		/* The same, but the third round succeeds: only what failed is read, and what depends on it. */
		fixed();
		failing(file, i % 2);
		later();
		well();
		later();
		assert(osmo_l23_fdn_check("5551234") == -EACCES && !osmo_l23_fdn_check("030555"));
		commands = card.commands;
		later();
		assert(card.commands == commands);
	}
	/* EF-ADN said it is invalidated, then nothing more: that stands. */
	fixed();
	failing(0x6f3a, false);
	card.unreachable = 0x6f3a;
	for (unsigned n = 0; n < 6; n++)
		later();
	assert(osmo_l23_fdn_state() == 1 && osmo_l23_fdn_check("5551234") == -EACCES);

	/* On, but no list: refused, at first because it may still come. */
	for (unsigned select = 0; select < 2; select++) {
		fixed();
		failing(0x6f3b, select);
		assert(osmo_l23_fdn_check("030555") == -EAGAIN && osmo_l23_sms_last_reference() == 41);
		for (unsigned n = 0; n < 5; n++)
			later();
		assert(osmo_l23_fdn_state() == 1 && osmo_l23_fdn_check("030555") == -EACCES);
	}
	fixed();
	failing(0x6f3b, false);
	well();
	later();
	assert(!osmo_l23_fdn_check("030555"));
	/* One record: the others count at once. The long number's end is read again with the list. */
	memset(ext2, 0xff, sizeof(ext2));
	memcpy(ext2[1], (uint8_t[]){2, 2, 0x66, 0xf7}, 4);
	card_put(0x7f10, 0x6f4b, 13, ext2, sizeof(ext2));
	for (unsigned record = 1; record <= 8; record += 7) {
		fixed();
		take_out();
		card.silent = 0x6f3b;
		card.bad_record = (uint8_t)record;
		gsm_subscr_insert(ms);
		run(-1u);
		assert(!osmo_l23_fdn_check("030555") && !osmo_l23_fdn_check("11112222333344445555667"));
		assert(osmo_l23_fdn_check("+49301234") == (record == 1 ? -EACCES : 0));
		well();
		later();
		assert(!osmo_l23_fdn_check("+49301234") && !osmo_l23_fdn_check("11112222333344445555667"));
	}
	take_out();
	osmo_gettimeofday_override = false;
}

/* The change that was asked for: its one result, and how often PIN2 went to the card. */
static void result(int asked, int code, int result, int tries, unsigned verifies) {
	int events = verdict.events;
	unsigned before = card.pin2_verifies;

	assert(!asked && change_queued);
	struct l23_fdn_change *c = change_queued;
	change_queued = NULL;
	l23_fdn_change_run(ms, c);
	run(-1u);
	assert(verdict.events == events + 1 && verdict.code == code && verdict.result == result &&
	       verdict.tries == tries && card.pin2_verifies == before + verifies);
}

static const uint8_t *record(unsigned n) { return card_file(0x6f3b)->data + (n - 1) * 16; }

/* Names as the card keeps them, and back. */
static void names_coded(void) {
	static const struct { const char *text; int n; uint8_t first; } cases[] = {
	        {"", 0, 0}, {"Ab", 2, 'A'}, {"@[", 3, 0}, /* an escape in front of the bracket */
	        {"\u0410\u043d\u043d\u0430 M", 9, 0x81}, /* one half page and GSM characters */
	        {"\u4e2d\u0416", 5, 0x80}, {"\u00e7", 3, 0x80}, {"\u20ac", 2, 27}};
	uint8_t data[40];
	char text[64];

	for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
		int n = cases[i].n;
		memset(data, 0xff, sizeof(data));
		assert(stk_alpha_encode(cases[i].text, data, sizeof(data)) == n);
		assert(!n || data[0] == cases[i].first);
		assert(!stk_alpha(data, 14, text, sizeof(text)));
		assert(!strcmp(text, cases[i].text));
		assert(!n || stk_alpha_encode(cases[i].text, data, (size_t)n - 1) == -E2BIG);
	}
	assert(stk_alpha_encode("\xf0\x9f\x98\x80", data, sizeof(data)) == -EILSEQ);
	assert(stk_alpha_encode("a\xd0", data, sizeof(data)) == -EILSEQ);
}

/* Switching fixed dialling and writing its list (stock-sim.md 2.8). */
static void edits(void) {
	struct l23_fdn_entry e;

	osmo_gettimeofday_override = true;
	begin();
	the_list();
	memset(ext2, 0xff, sizeof(ext2));
	memcpy(ext2[1], (uint8_t[]){2, 2, 0x66, 0xf7}, 4);
	card_put(0x7f10, 0x6f4b, 13, ext2, sizeof(ext2));
	card_file(0x6f3a)->pin2 = card_file(0x6f3b)->pin2 = card_file(0x6f4b)->pin2 = true;
	assert(osmo_l23_fdn_switch(true, "2222") == -EAGAIN || !ms->subscr.sim_valid);
	insert(-1u);

	/* The list can be seen while it is off. */
	assert(!osmo_l23_fdn_state() && osmo_l23_fdn_count() == 8);
	assert(!osmo_l23_fdn_get(1, &e) && !strcmp(e.number, "+49301234") && !strcmp(e.name, "Ab") && !e.cut);
	assert(!osmo_l23_fdn_get(3, &e) && !strcmp(e.number, "*100#"));
	assert(!osmo_l23_fdn_get(4, &e) && !strcmp(e.number, "0800??77"));
	assert(!osmo_l23_fdn_get(5, &e) && !strcmp(e.number, "11112222333344445555667"));
	assert(!osmo_l23_fdn_get(6, &e) && !e.number[0] && !e.name[0]);
	assert(osmo_l23_fdn_get(0, &e) == -EINVAL && osmo_l23_fdn_get(9, &e) == -EINVAL);

	/* What the phone can judge doesn't reach the card. */
	static const char *const bad[] = {"", "222", "222222222", "22a2", "2 22"};
	for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
		assert(osmo_l23_fdn_switch(true, bad[i]) == -EINVAL);
		assert(osmo_l23_fdn_write(6, "", "112", bad[i]) == -EINVAL);
	}
	assert(osmo_l23_fdn_switch(false, "2222") == -EPERM);
	assert(osmo_l23_fdn_write(9, "", "112", "2222") == -EINVAL);
	assert(osmo_l23_fdn_write(6, "", "123456789012345678901", "2222") == -E2BIG);
	assert(osmo_l23_fdn_write(6, "Abc", "112", "2222") == -ENAMETOOLONG);
	assert(osmo_l23_fdn_write(6, "\xff", "112", "2222") == -EILSEQ);
	assert(osmo_l23_fdn_write(6, "", "1x2", "2222") == -EINVAL);
	assert(osmo_l23_fdn_write(6, "", "+", "2222") == -EINVAL && !change_queued);

	/* Nothing typed: the card asks for PIN2, and no try is gone. Then a wrong one, once. */
	result(osmo_l23_fdn_switch(true, NULL), L23_SIM_FDN_ON, SIEGSM_PIN_WRONG, 3, 0);
	result(osmo_l23_fdn_switch(true, "9999"), L23_SIM_FDN_ON, SIEGSM_PIN_WRONG, 2, 1);
	assert(!osmo_l23_fdn_state() && !card_file(0x6f3a)->invalid);
	/* On at once, with the list that is known. */
	result(osmo_l23_fdn_switch(true, "2222"), L23_SIM_FDN_ON, SIEGSM_PIN_OK, 0, 1);
	assert(card_file(0x6f3a)->invalid && osmo_l23_fdn_state() == 1);
	assert(!osmo_l23_fdn_check("030555") && osmo_l23_fdn_check("5551234") == -EACCES);
	assert(osmo_l23_fdn_switch(true, "2222") == -EPERM);

	/* The list changes with the card. One at a time. */
	int asked = osmo_l23_fdn_write(6, "Z", "+555?234", NULL);
	assert(osmo_l23_fdn_write(7, "", "112", NULL) == -EBUSY);
	result(asked, L23_SIM_FDN_WRITE, SIEGSM_PIN_OK, 0, 0);
	static const uint8_t written[16] = {'Z',  0xff, 5,    0x91, 0x55, 0xd5, 0x32, 0xf4,
	                                    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
	assert(!memcmp(record(6), written, 16));
	assert(!osmo_l23_fdn_check("+5551234") && osmo_l23_fdn_check("5551234") == -EACCES);
	assert(!osmo_l23_fdn_get(6, &e) && !strcmp(e.number, "+555?234") && !strcmp(e.name, "Z"));
	/* Twenty digits just fit; an emptied place allows nothing, and frees its long number's end. */
	result(osmo_l23_fdn_write(7, "", "12345678901234567890", NULL), L23_SIM_FDN_WRITE, SIEGSM_PIN_OK, 0, 0);
	assert(!osmo_l23_fdn_check("123456789012345678905"));
	result(osmo_l23_fdn_write(5, "x", "", NULL), L23_SIM_FDN_WRITE, SIEGSM_PIN_OK, 0, 0);
	for (unsigned i = 0; i < 16; i++)
		assert(record(5)[i] == 0xff);
	assert(card_file(0x6f4b)->data[13] == 0xff && card_file(0x6f4b)->data[14] == 0xff);
	assert(osmo_l23_fdn_check("11112222333344445555667") == -EACCES);

	/* The same after the card was read again: PIN2 is asked for again. */
	card.pin2_open = false;
	insert(-1u);
	assert(osmo_l23_fdn_state() == 1 && !osmo_l23_fdn_check("+5551234"));
	result(osmo_l23_fdn_write(1, "", "", NULL), L23_SIM_FDN_WRITE, SIEGSM_PIN_WRONG, 3, 0);
	assert(!osmo_l23_fdn_check("+49301234"));

	/* A command that was carried out without an answer: not repeated, and the files tell. */
	card.lost = 0x44;
	result(osmo_l23_fdn_switch(false, "2222"), L23_SIM_FDN_OFF, SIEGSM_PIN_ERROR, 0, 1);
	assert(!card_file(0x6f3a)->invalid && !osmo_l23_fdn_state() && osmo_l23_fdn_count() == 8);
	card.lost = 0x04;
	result(osmo_l23_fdn_switch(true, NULL), L23_SIM_FDN_ON, SIEGSM_PIN_ERROR, 0, 0);
	assert(osmo_l23_fdn_state() == 1 && osmo_l23_fdn_check("5551234") == -EACCES);
	card.lost = 0xdc;
	result(osmo_l23_fdn_write(7, "", "99", NULL), L23_SIM_FDN_WRITE, SIEGSM_PIN_ERROR, 0, 0);
	assert(!osmo_l23_fdn_check("991") && osmo_l23_fdn_count() == 8);
	result(osmo_l23_fdn_switch(false, NULL), L23_SIM_FDN_OFF, SIEGSM_PIN_OK, 0, 0);
	assert(!osmo_l23_fdn_state() && !osmo_l23_fdn_check("5551234"));

	/* The last tries. */
	card.pin2_open = false;
	card.pin2_tries = 1;
	result(osmo_l23_fdn_switch(true, "9999"), L23_SIM_FDN_ON, SIEGSM_PIN_BLOCKED, 0, 1);
	result(osmo_l23_fdn_switch(true, NULL), L23_SIM_FDN_ON, SIEGSM_PIN_BLOCKED, 0, 0);

	/* The card goes between PIN2 and the command; or before. */
	card.pin2_tries = 3;
	assert(!osmo_l23_fdn_switch(true, "2222"));
	int events = verdict.events;
	l23_fdn_change_run(ms, change_queued);
	change_queued = NULL;
	run(1);
	take_out();
	assert(verdict.events == events + 1 && verdict.result == SIEGSM_PIN_ERROR && !card_file(0x6f3a)->invalid);
	insert(-1u);
	assert(verdict.events == events + 1);
	assert(!osmo_l23_fdn_switch(true, "2222"));
	take_out();
	unsigned verifies = card.pin2_verifies;
	l23_fdn_change_run(ms, change_queued);
	change_queued = NULL;
	assert(verdict.events == events + 2 && verdict.result == SIEGSM_PIN_ERROR &&
	       card.pin2_verifies == verifies);

	/* Switched on while the list is still being read: refused until it is there. */
	card.unreachable = 0x6f3b;
	gsm_subscr_insert(ms);
	run(-1u);
	assert(!osmo_l23_fdn_state() && osmo_l23_fdn_count() == -EAGAIN && !osmo_l23_fdn_check("5551234"));
	assert(osmo_l23_fdn_write(1, "", "", "2222") == -EAGAIN);
	card.unreachable = 0;
	result(osmo_l23_fdn_switch(true, "2222"), L23_SIM_FDN_ON, SIEGSM_PIN_OK, 0, 1);
	assert(osmo_l23_fdn_state() == 1 && osmo_l23_fdn_check("5551234") == -EACCES &&
	       !osmo_l23_fdn_check("030555"));

	/* The table of services comes late: the list can be edited all the same. */
	card_file(0x6f3a)->invalid = false;
	take_out();
	card.unreachable = 0x6f38;
	gsm_subscr_insert(ms);
	run(-1u);
	assert(osmo_l23_fdn_count() == -ENOTSUP && !osmo_l23_fdn_check("5551234"));
	card.unreachable = 0;
	later();
	assert(!osmo_l23_fdn_state() && osmo_l23_fdn_count() == 8);

	/* A SIM without the service. */
	card_file(0x6f3a)->invalid = false;
	card_put(0x7f20, 0x6f38, 0, sst_plain, sizeof(sst_plain));
	insert(-1u);
	assert(osmo_l23_fdn_count() == -ENOTSUP && osmo_l23_fdn_get(1, &e) == -ENOTSUP);
	assert(osmo_l23_fdn_switch(true, "2222") == -ENOTSUP);
	assert(osmo_l23_fdn_write(1, "", "1", "2222") == -ENOTSUP);
	take_out();
	osmo_gettimeofday_override = false;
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
	card_put(0x7f20, 0x6fae, 0, &phase3, 1);
	insert(-1u);
	assert(toolkit);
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

	card_put(0x7f20, 0x6f11, 0, flags, sizeof(flags));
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

static const char *name_of(unsigned mcc, unsigned mnc, unsigned lac, bool home, size_t space) {
	static char name[64];
	struct osmo_plmn_id plmn = {.mcc = (uint16_t)mcc, .mnc = (uint16_t)mnc};

	memset(name, '~', sizeof(name));
	l23_network_name(&plmn, (uint16_t)lac, home, name, space);
	assert(memchr(name, 0, space) && name[space] == '~');
	return name;
}
#define IS(mcc, mnc, lac, home, want) assert(!strcmp(name_of(mcc, mnc, lac, home, 17), want))

static void names(void) {
	static uint8_t sst[15], spn[17], opl[5][8], pnn[3][24];
	static const uint8_t info[] = {0x43, 6, 0x85, 0xce, 0x32, 0x9d, 0x56, 0x03, /* "Net45" */
	                               0x45, 5, 0x90, 0x04, 0x11, 0x04, 0x12};

	begin();
	insert(-1u);
	IS(262, 99, 7, true, "262-99");
	IS(1, 1, 7, true, "001-01");
	IS(234, 15, 7, false, "Vodafone");

	/* What the network sent, whichever message: each network keeps its own. */
	ms->cellsel.sel_cgi.lai.plmn = (struct osmo_plmn_id){.mcc = 262, .mnc = 99};
	l23_names_received(info, sizeof(info));
	IS(262, 99, 7, true, "Net45");
	assert(!strcmp(name_of(262, 99, 7, true, 5), "\u0411\u0412"));
	assert(!strcmp(name_of(262, 99, 7, true, 4), "\u0411"));
	IS(262, 98, 7, true, "262-98");
	for (unsigned i = 1; i <= 3; i++) {
		ms->cellsel.sel_cgi.lai.plmn.mnc = (uint16_t)i;
		l23_names_received(info, 8);
		l23_names_received(info, 8);
	}
	IS(262, 99, 7, true, "Net45");
	ms->cellsel.sel_cgi.lai.plmn.mnc = 4;
	l23_names_received(info, 8);
	IS(262, 99, 7, true, "262-99");
	/* Cut anywhere, a reserved coding, no text: nothing. */
	ms->cellsel.sel_cgi.lai.plmn.mnc = 99;
	for (size_t n = 0; n < 8; n++) {
		uint8_t *cut = malloc(n + 1);
		memcpy(cut + 1, info, n);
		l23_names_received(cut + 1, n);
		free(cut);
	}
	l23_names_received((const uint8_t[]){0x43, 2, 0xa0, 0x41}, 4);
	l23_names_received((const uint8_t[]){0x43, 1, 0x80, 0x45, 0}, 5);
	l23_names_received((const uint8_t[]){0x45, 2, 0x90, 0x04}, 4);
	IS(262, 99, 7, true, "262-99");
	/* A name of 7 characters leaves 7 bits; a line break becomes a space. */
	l23_names_received((const uint8_t[]){0x43, 8, 0x87, 0x41, 0xa1, 0x82, 0x58, 0x34, 0x1e, 0x01}, 10);
	IS(262, 99, 7, true, "AB DEFG");

	/* CPHS: only at home. */
	card_put(0x7f20, 0x6f14, 0, "Cphs One\xff\xffx", 11);
	card_put(0x7f20, 0x6f18, 0, "C1\xff", 3);
	insert(-1u);
	IS(262, 98, 7, true, "Cphs One");
	assert(!strcmp(name_of(262, 98, 7, true, 8), "C1"));
	IS(262, 98, 7, false, "262-98");

	/* The card's own name: instead of the network's, or only beside it. */
	memset(sst, 0, sizeof(sst));
	sst[4] = 3; /* 17 */
	memset(spn, 0xff, sizeof(spn));
	memcpy(spn, "\0My\nSim", 7);
	card_put(0x7f20, 0x6f38, 0, sst, sizeof(sst));
	card_put(0x7f20, 0x6f46, 0, spn, sizeof(spn));
	insert(-1u);
	IS(262, 98, 7, true, "My Sim");
	IS(262, 98, 7, false, "262-98");
	spn[0] = 1;
	insert(-1u);
	IS(262, 98, 7, true, "262-98");
	spn[1] = 0xff;
	insert(-1u);
	IS(262, 98, 7, true, "Cphs One");

	/* By area. 262-9x with a digit left open, 310-26 written with a third digit. */
	memset(pnn, 0xff, sizeof(pnn));
	memcpy(pnn[0], "\x43\x05\x90\0H\0o", 7);
	memcpy(pnn[1], "\x43\x07\x90\0A\0r\0e\x45\x03\x90\0a", 14);
	memcpy(pnn[2], "\x43\xf0\x90\0X", 5); /* longer than its record */
	card_put(0x7f20, 0x6fc5, 24, pnn, sizeof(pnn));
	sst[12] = 0x30; /* 51 */
	insert(-1u);
	IS(262, 98, 7, true, "Ho"); /* no list: record 1 at home */
	IS(262, 98, 7, false, "262-98");
	static const uint8_t list[5][8] = {
	        {0x62, 0xf2, 0xd9, 0x01, 0x00, 0x01, 0xff, 2}, {0x62, 0xf2, 0x89, 0x02, 0x00, 0x02, 0x00, 0},
	        {0x13, 0x00, 0x62, 0x00, 0x00, 0xff, 0xfe, 1}, {0x62, 0xf2, 0x79, 0, 0, 0xff, 0xfe, 3},
	        {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}};
	memcpy(opl, list, sizeof(opl));
	card_put(0x7f20, 0x6fc6, 8, opl, sizeof(opl));
	sst[12] = 0xf0; /* and 52 */
	insert(-1u);
	IS(262, 98, 0x100, true, "Are");
	IS(262, 98, 0x1ff, false, "Are");
	IS(262, 98, 0x300, true, "Are"); /* no area fits: the network's first record */
	IS(310, 26, 5, false, "Ho");
	assert(!strcmp(name_of(262, 98, 0x100, true, 3), "a"));
	opl[0][0] = 0;
	insert(-1u);
	IS(262, 98, 0x200, true, "Cphs One"); /* record 0 */
	IS(262, 97, 0x200, false, "262-97");  /* record 3, broken */
	/* Records too short. */
	card_put(0x7f20, 0x6fc6, 7, opl, 35);
	insert(-1u);
	IS(262, 98, 0x100, true, "Cphs One");
	take_out();
	assert(!toolkit);
	IS(262, 98, 7, true, "262-98");
}

static struct l23_status shown(unsigned mcc, unsigned mnc, const char *sim, uint8_t registration) {
	struct l23_status s = {.registration = registration};
	struct osmo_plmn_id plmn = {.mcc = (uint16_t)mcc, .mnc = (uint16_t)mnc};

	l23_network_names(&plmn, 7, sim, &s);
	return s;
}
#define SHOWS(mcc, mnc, sim, registration, network, below) do { \
	struct l23_status s_ = shown(mcc, mnc, sim, registration); \
	assert(!strcmp(s_.name, network) && !strcmp(s_.provider, below)); \
} while (0)

/* An UCS-2 name element with the first n letters of the Cyrillic alphabet. */
static size_t cyrillic(uint8_t *ie, uint8_t tag, unsigned n) {
	ie[0] = tag;
	ie[1] = (uint8_t)(1 + 2 * n);
	ie[2] = 0x90;
	for (unsigned i = 0; i < n; i++) {
		ie[3 + 2 * i] = 4;
		ie[4 + 2 * i] = (uint8_t)(0x10 + i);
	}
	return 3 + 2 * n;
}

/* Whole names, and the provider below the network's (stock-sim.md 5.2, 5.5, 5.15). */
static void whole_names(void) {
	static uint8_t sst[15], spn[17];
	uint8_t ies[128];

	begin();
	memset(sst, 0, sizeof(sst));
	sst[4] = 3; /* 17 */
	memset(spn, 0xff, sizeof(spn));
	memcpy(spn, "\0My Sim", 7);
	card_put(0x7f20, 0x6f38, 0, sst, sizeof(sst));
	card_put(0x7f20, 0x6f46, 0, spn, sizeof(spn));
	insert(-1u);
	SHOWS(262, 98, "262981", L23_REGISTERED, "My Sim", "");
	SHOWS(234, 15, "262981", L23_ROAMING, "Vodafone", "My Sim");
	SHOWS(234, 15, "262981", L23_UNREGISTERED, "Vodafone", "");
	/* On a network that stands for the SIM's own: the provider alone. */
	SHOWS(214, 1, "214041234567890", L23_ROAMING, "My Sim", "");
	SHOWS(262, 3, "262131234567890", L23_ROAMING, "My Sim", "");
	SHOWS(262, 3, "262141234567890", L23_ROAMING, "My Sim", "");
	assert(!strcmp(shown(262, 3, "262141", L23_ROAMING).operator, "My Sim"));
	assert(!strcmp(shown(214, 3, "214041", L23_ROAMING).provider, "My Sim"));
	assert(!strcmp(shown(262, 3, "", L23_ROAMING).provider, "My Sim"));
	spn[0] = 1;
	insert(-1u);
	SHOWS(262, 98, "262981", L23_REGISTERED, "262-98", "My Sim");
	SHOWS(262, 3, "262141", L23_ROAMING, "My Sim", "");
	assert(!strcmp(shown(262, 3, "262131", L23_ROAMING).provider, "My Sim"));

	/* 18 letters fit, 19 make way for the short name; without one they stay, 24 at most. */
	ms->cellsel.sel_cgi.lai.plmn = (struct osmo_plmn_id){.mcc = 262, .mnc = 98};
	for (unsigned n = 17; n <= 30; n++) {
		size_t len = cyrillic(ies, 0x43, n);
		l23_names_received(ies, len);
		struct l23_status s = shown(262, 98, "262981", L23_REGISTERED);
		assert(strlen(s.name) == 2 * (n < 24 ? n : 24) && !strcmp(s.provider, "My Sim"));
		assert(strlen(s.operator) == 16);
		len += cyrillic(ies + len, 0x45, 3);
		l23_names_received(ies, len);
		s = shown(262, 98, "262981", L23_REGISTERED);
		assert(strlen(s.name) == (n <= 18 ? 2 * n : 6) && strlen(s.operator) == 6);
	}
	/* A provider with the network's name isn't repeated. */
	l23_names_received((const uint8_t[]){0x43, 7, 0x86, 0xcd, 0x3c, 0x68, 0x9a, 0x6e, 0x03}, 9);
	struct l23_status s = shown(262, 98, "262981", L23_REGISTERED);
	assert(!strcmp(s.name, "My Sim") && !s.provider[0]);
	take_out();
	assert(!shown(262, 98, "262981", L23_REGISTERED).provider[0]);
}

static bool known(unsigned item) {
	sim_info(&info);
	return info.have[item] != 0;
}

/* osmo_l23_sim_look(): every file and record once, one job at a time. */
static void look(void) {
	static const uint8_t iccid[10] = {0x98, 0x11}, languages[4] = {1, 0, 0xff, 0xff}, admin[4] = {0, 0, 0, 3};
	static const uint8_t forbidden[12] = {0x00, 0xf1, 0x20, 0xff, 0xff, 0xff};
	uint8_t sms[4 * 20] = {[0] = 3, [40] = 7};
	uint8_t people[4 * 16];

	memset(people, 0xff, sizeof(people));
	number(people + 16, "12345", 0, 0xff);
	begin();
	memset(fdn, 0xff, sizeof(fdn));
	card_put(0x3f00, 0x2fe2, 0, iccid, sizeof(iccid));
	card_put(0x7f20, 0x6f05, 0, languages, sizeof(languages));
	card_put(0x7f20, 0x6fad, 0, admin, sizeof(admin));
	card_put(0x7f20, 0x6f7b, 0, forbidden, sizeof(forbidden));
	card_put(0x7f10, 0x6f3c, 20, sms, sizeof(sms));
	card_put(0x7f10, 0x6f3a, 16, people, sizeof(people));
	sim_record_start(&(struct sim_status){.state = SIM_UP});
	ms->mmlayer.state = GSM48_MM_ST_MM_IDLE;
	card.dir = 0x3f00;

	/* The PIN isn't given: only what any card tells without. */
	pin_given = false;
	l23_look_queued();
	assert(osmo_l23_sim_looking());
	l23_look_run(ms, true);
	run(-1u);
	assert(!osmo_l23_sim_looking());
	assert(known(SIM_ITEM_ICCID) && known(SIM_ITEM_ADMIN) && !known(SIM_ITEM_FORBIDDEN));
	assert(info.usim == 0 && !info.lists[SIM_LIST_SMS].places);

	/* A connection: it waits, and goes on after it. */
	pin_given = true;
	ms->mmlayer.state = GSM48_MM_ST_WAIT_NETWORK_CMD;
	unsigned before = card.commands;
	l23_look_run(ms, true);
	run(-1u);
	assert(osmo_l23_sim_looking() && card.commands == before);
	ms->mmlayer.state = GSM48_MM_ST_MM_IDLE;
	for (int i = 0; i < 100 && osmo_l23_sim_looking(); i++) {
		usleep(20000);
		run(-1u);
	}
	assert(!osmo_l23_sim_looking() && known(SIM_ITEM_FORBIDDEN) && known(SIM_ITEM_LOCATION));
	assert(info.lists[SIM_LIST_SMS].places == 4 && info.lists[SIM_LIST_SMS].read == 4);
	assert(info.lists[SIM_LIST_SMS].used == 2 && info.lists[SIM_LIST_SMS].unread == 1);
	assert(info.lists[SIM_LIST_CONTACTS].places == 4 && info.lists[SIM_LIST_CONTACTS].used == 1);
	assert(info.lists[SIM_LIST_CONTACTS].read == 4 && info.lists[SIM_LIST_FIXED].read == 8);

	/* A call ends it after the job under way. */
	l23_look_run(ms, true);
	run(1);
	radio_call = true;
	before = card.commands;
	run(-1u);
	assert(!osmo_l23_sim_looking() && card.commands <= before + 6); /* with the way to the directory */
	radio_call = false;

	/* Only what isn't known: the rest, and then nothing. */
	l23_look_run(ms, false);
	run(-1u);
	before = card.commands;
	l23_look_run(ms, false);
	run(-1u);
	assert(!osmo_l23_sim_looking() && card.commands == before);

	/* Nobody to read for. */
	l23_look_queued();
	l23_look_run(NULL, true);
	assert(!osmo_l23_sim_looking());

	/* GSM turned off with a job under way: its late answer changes nothing, and the next reading works. */
	l23_look_run(ms, true);
	assert(osmo_l23_sim_looking());
	l23_look_stop();
	assert(!osmo_l23_sim_looking());
	before = card.commands;
	run(-1u);
	assert(!osmo_l23_sim_looking() && card.commands <= before + 6);
	before = card.commands;
	l23_look_run(ms, true);
	run(-1u);
	assert(!osmo_l23_sim_looking() && card.commands > before + 20);
}

/* An ICCID file longer than GSM 11.11's ten bytes: 20 digits, and nothing behind them. Without the
 * location file what lies behind stays as the start left it. */
static void long_iccid(void) {
	static uint8_t iccid[255];

	memset(iccid, 0x21, sizeof(iccid));
	for (unsigned size = 1; size <= sizeof(iccid); size++) {
		begin();
		memset(fdn, 0xff, sizeof(fdn));
		card_file(0x6f7e)->id = 0;
		card_put(0x3f00, 0x2fe2, 0, iccid, size);
		insert(-1u);
		assert(attached == 1 && ms->subscr.sim_valid);
		assert(strlen(ms->subscr.iccid) == OSMO_MIN(2 * size, 20));
		assert(ms->subscr.tmsi == GSM_RESERVED_TMSI);
	}
	take_out();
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
	unreadable();
	names_coded();
	edits();
	messages();
	waiting();
	names();
	whole_names();
	look();
	long_iccid();
	return 0;
}
