/* SPDX-License-Identifier: MIT */
/* A PIN or PUK from the user to the card's line and back, through the real l23_sim.c, layer23's
 * subscriber.c and sim.c, l1.c, gsm_l1.c and card.c: whatever the card does, each entry reaches it
 * once, the tries told are its own, and the next entry gets through. */
#include "../platform/fake_card.h"

#include <l1ctl_proto.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/select.h>
#undef LOGP
#define LOGP(...) ((void)0)
#include "subscriber.c"
#include "sim.c"

#include <siegsm/l1.h>
#include <siegsm/siegsm.h>
#include <siegsm/l23/osmo_l23_fdn.h>
#include <siegsm/l23/osmo_l23_sim.h>
#include "l23_files.h"

LLIST_HEAD(ms_list);
struct l23_global_config l23_cfg;
int test_l1_sim_request(const uint8_t *apdu, size_t n);

void osmo_l23_call_set_sim_ecc(const uint8_t *r, size_t n) { (void)r; (void)n; }
void l23_vty_ms_notify(struct osmocom_ms *ms, const char *f, ...) { (void)ms; (void)f; }
int sap_send_apdu(struct osmocom_ms *ms, uint8_t *a, uint16_t n) { (void)ms; (void)a; (void)n; abort(); }

static struct osmocom_ms *ms;
static uint8_t queued[300];
static size_t queued_len;
static int attached, detached;

int l1ctl_tx_sim_req(struct osmocom_ms *m, uint8_t *data, uint16_t n) {
	assert(m == ms && !queued_len && n <= sizeof(queued));
	memcpy(queued, data, n);
	queued_len = n;
	return 0;
}

int osmo_l1ctl_inproc_rx(const uint8_t *msg, size_t len) {
	struct msgb *m = msgb_alloc(400, "conf");

	assert(msg[0] == L1CTL_SIM_CONF && len >= 4);
	memcpy(msgb_put(m, len - 4), msg + 4, len - 4);
	sim_apdu_resp(ms, m);
	return 0;
}

static struct { int events, result, tries, code; } pin, puk, other;

void toolkit_look(void) {}

void siegsm_event_code_result(enum l23_sim_code code, enum siegsm_pin_result result, uint8_t tries) {
	other.events++;
	other.code = code;
	other.result = result;
	other.tries = tries;
}

void siegsm_event_pin_result(enum siegsm_pin_result result, uint8_t tries) {
	pin.events++;
	pin.result = result;
	pin.tries = tries;
}

void siegsm_event_puk_result(enum siegsm_pin_result result, uint8_t tries) {
	puk.events++;
	puk.result = result;
	puk.tries = tries;
}

static int on_signal(unsigned s, unsigned sig, void *h, void *d) {
	(void)s; (void)h; (void)d;
	attached += sig == S_L23_SUBSCR_SIM_ATTACHED;
	detached += sig == S_L23_SUBSCR_SIM_DETACHED;
	return 0;
}

/* layer23's loop until nothing is left to do. */
static void run(void) {
	for (int idle = 0; idle < 3;) {
		osmo_select_main(1);
		gsm_sim_job_dequeue(ms);
		if (!queued_len) {
			idle++;
			continue;
		}
		uint8_t apdu[300];
		size_t n = queued_len;
		memcpy(apdu, queued, n);
		queued_len = 0;
		(void)test_l1_sim_request(apdu, n);
		idle = 0;
	}
	assert(!ms->sim.job_msg);
}

static bool asked(void) { return ms->subscr.sim_valid && ms->subscr.sim_pin_required; }

static void insert(unsigned tries, unsigned puk_tries) {
	struct sim_atr atr;

	sim_stop();
	card_insert(1);
	card.gone = true;
	assert(sim_start(&atr) != 0); /* forgets the last test's PIN */
	card.gone = false;
	card.tries = tries;
	card.puk_tries = puk_tries;
	ms->subscr.sim_valid = ms->subscr.sim_pin_required = false;
	attached = detached = 0;
	assert(!osmo_l23_sim_insert());
	run();
	assert(asked() && !card.verifies && l1_pin_tries() == (int)tries);
}

/* One entry: exactly one VERIFY, one event. */
static void type(const char *digits, int result, int tries) {
	unsigned verifies = card.verifies, unblocks = card.unblocks;
	int events = pin.events;

	assert(!osmo_l23_sim_pin(digits));
	run();
	assert(card.verifies == verifies + !card.gone && card.unblocks == unblocks);
	assert(pin.events == events + 1 && pin.result == result && pin.tries == tries);
}

static void type_puk(const char *digits, const char *new_pin, int result, int tries) {
	unsigned verifies = card.verifies, unblocks = card.unblocks;
	int events = puk.events;

	assert(!osmo_l23_sim_unblock(digits, new_pin));
	run();
	assert(card.unblocks == unblocks + !card.gone && card.verifies == verifies);
	assert(puk.events == events + 1 && puk.result == result && puk.tries == tries);
}

static void lose(uint8_t ins, unsigned times) {
	card.lose = ins;
	card.lose_times = times;
}

static void read_on(void) {
	assert(!ms->subscr.sim_pin_required && ms->subscr.sim_valid && attached == 1 && !detached);
	assert(!strcmp(ms->subscr.imsi, "001010000000000"));
}

static void pins(void) {
	/* No answer to a wrong PIN, which the card has counted. */
	insert(3, 10);
	lose(0x20, 1);
	type("9999", SIEGSM_PIN_ERROR, 2);
	assert(asked() && !detached && l1_pin_tries() == 2);
	type("9999", SIEGSM_PIN_WRONG, 1);
	type("1234", SIEGSM_PIN_OK, 0);
	read_on();
	assert(card.verifies == 3);

	/* The last try, without an answer: the PUK is next. */
	insert(1, 10);
	lose(0x20, 1);
	type("9999", SIEGSM_PIN_BLOCKED, 0);
	assert(asked() && !l1_pin_tries() && l1_puk_tries() == 10);

	/* Another status word. */
	insert(3, 10);
	card.odd_sw1 = 0x6f;
	type("9999", SIEGSM_PIN_ERROR, 2);
	card.odd_sw1 = 0;
	type("1234", SIEGSM_PIN_OK, 0);
	read_on();

	/* STATUS stays without an answer too: the tries are unknown. */
	insert(3, 10);
	lose(0x20, 1);
	assert(!osmo_l23_sim_pin("9999"));
	osmo_select_main(1);
	gsm_sim_job_dequeue(ms);
	uint8_t apdu[300];
	size_t n = queued_len;
	memcpy(apdu, queued, n);
	queued_len = 0;
	card.gone_after = 0x20;
	(void)test_l1_sim_request(apdu, n);
	run();
	assert(card.verifies == 1 && pin.result == SIEGSM_PIN_ERROR && !pin.tries);
	assert(asked() && l1_pin_tries() == -1 && l1_puk_tries() == -1);
	/* A card that is gone gets nothing, and says so each time. */
	type("1234", SIEGSM_PIN_ERROR, 0);
	assert(asked() && card.verifies == 1);
	/* It is back: nothing goes out until the user types. */
	card.gone = false;
	run();
	assert(card.verifies == 1);
	type("1234", SIEGSM_PIN_OK, 0);
	read_on();
}

static void puks(void) {
	insert(0, 10);
	lose(0x2c, 1);
	type_puk("87654321", "5678", SIEGSM_PIN_ERROR, 9);
	assert(asked() && !detached && !l1_pin_tries());
	card.odd_sw1 = 0x6f;
	type_puk("87654321", "5678", SIEGSM_PIN_ERROR, 8);
	card.odd_sw1 = 0;
	type_puk("87654321", "5678", SIEGSM_PIN_WRONG, 7);
	/* The right one, its answer lost: the PIN is free again, and the new one opens the card. */
	lose(0x2c, 1);
	type_puk("12345678", "5678", SIEGSM_PIN_ERROR, 10);
	assert(asked() && l1_pin_tries() == 3 && card.unblocks == 4);
	type("5678", SIEGSM_PIN_OK, 0);
	read_on();

	/* The last PUK try without an answer: the card is dead, and the user is told. */
	insert(0, 1);
	lose(0x2c, 1);
	type_puk("87654321", "5678", SIEGSM_PIN_BLOCKED, 0);
	assert(asked() && card.unblocks == 1);

	insert(0, 10);
	card.gone = true;
	type_puk("12345678", "5678", SIEGSM_PIN_ERROR, 0);
	assert(asked() && l1_puk_tries() == -1 && !card.unblocks);
	card.gone = false;
	type_puk("12345678", "5678", SIEGSM_PIN_OK, 0);
	read_on();
}

/* Writes the location, as after a location update. */
static void write_loci(void) {
	assert(!gsm_subscr_write_loci(ms));
	run();
}

/* A card that was read is reset and its PIN may not be sent again: the user is asked, and layer23
 * does not take the card for a new one. */
static void lost(void) {
	insert(3, 10);
	type("1234", SIEGSM_PIN_OK, 0);
	read_on();
	unsigned starts = card.starts;
	lose(0xa4, 1);
	write_loci();
	assert(card.starts > starts && card.verifies == 2 && !ms->subscr.sim_pin_required);
	card.tries = 2;
	lose(0xa4, 1);
	write_loci();
	run();
	assert(card.verifies == 2 && asked() && l1_pin_tries() == 2);
	type("1234", SIEGSM_PIN_OK, 0);
	read_on();
	assert(card.verifies == 3);
}

/* One of the other commands: once on the line, one event, no VERIFY and no UNBLOCK of CHV1. */
static void code(enum l23_sim_code c, const char *now, const char *next, int result, int tries) {
	unsigned verifies = card.verifies, unblocks = card.unblocks, codes = card.codes;
	int events = other.events;

	assert(!osmo_l23_sim_code(c, now, next));
	run();
	assert(card.codes == codes + !card.gone && card.verifies == verifies && card.unblocks == unblocks);
	assert(other.events == events + 1 && other.code == (int)c && other.result == result &&
	       other.tries == tries);
}

static void codes(void) {
	insert(3, 10);
	assert(l1_pin_on() == 1 && l1_pin2_tries() == 3 && l1_puk2_tries() == 10);
	/* Nothing reaches a card that still asks for its PIN. */
	int events = other.events;
	assert(!osmo_l23_sim_code(L23_SIM_CHANGE_PIN, "1234", "5678"));
	run();
	assert(!card.codes && other.events == events + 1 && other.result == SIEGSM_PIN_ERROR);
	type("1234", SIEGSM_PIN_OK, 0);
	read_on();

	/* Bad lengths and digits end before the card. */
	static const char *const bad[] = {"", "123", "123456789", "12a4", "12 4", "*123"};
	for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
		assert(osmo_l23_sim_code(L23_SIM_CHANGE_PIN, bad[i], "5678") == -EINVAL);
		assert(osmo_l23_sim_code(L23_SIM_CHANGE_PIN, "1234", bad[i]) == -EINVAL);
		assert(osmo_l23_sim_code(L23_SIM_CHANGE_PIN2, "2222", bad[i]) == -EINVAL);
		assert(osmo_l23_sim_code(L23_SIM_UNBLOCK_PIN2, bad[i], "2222") == -EINVAL);
		assert(osmo_l23_sim_code(L23_SIM_PIN_OFF, bad[i], NULL) == -EINVAL);
	}
	assert(osmo_l23_sim_code(L23_SIM_UNBLOCK_PIN2, "1234567", "2222") == -EINVAL);
	assert(osmo_l23_sim_code(L23_SIM_CHANGE_PIN, "1234", NULL) == -EINVAL);
	assert(osmo_l23_sim_code(L23_SIM_PIN_ON, "1234", "1234") == -EINVAL);
	run();
	assert(!card.codes && other.events == events + 1);
	/* One at a time. */
	assert(!osmo_l23_sim_code(L23_SIM_CHANGE_PIN, "9999", "5678"));
	assert(osmo_l23_sim_code(L23_SIM_CHANGE_PIN, "9999", "5678") == -EBUSY);
	run();
	assert(card.codes == 1 && other.result == SIEGSM_PIN_WRONG && other.tries == 2);

	/* Change it; the card is reset, and the new one goes in by itself. */
	code(L23_SIM_CHANGE_PIN, "1234", "5678", SIEGSM_PIN_OK, 0);
	assert(!memcmp(card.pin, "5678\xff\xff\xff\xff", 8) && l1_pin_tries() == 3);
	lose(0xa4, 1);
	write_loci();
	assert(card.verifies == 2 && card.open && !asked());
	/* An answer that got lost: the card has the new one or not, the user finds out. */
	lose(0x24, 1);
	code(L23_SIM_CHANGE_PIN, "9999", "1234", SIEGSM_PIN_ERROR, 2);

	/* The question at the start, off and on. */
	insert(3, 10);
	type("1234", SIEGSM_PIN_OK, 0);
	code(L23_SIM_PIN_ON, "1234", NULL, SIEGSM_PIN_ERROR, 3);
	assert(!asked());
	code(L23_SIM_PIN_OFF, "9999", NULL, SIEGSM_PIN_WRONG, 2);
	assert(l1_pin_on() == 1);
	code(L23_SIM_PIN_OFF, "1234", NULL, SIEGSM_PIN_OK, 0);
	assert(card.pin_off && !l1_pin_on() && l1_pin_tries() == 3);
	code(L23_SIM_CHANGE_PIN, "1234", "5678", SIEGSM_PIN_ERROR, 3);
	lose(0xa4, 1);
	write_loci();
	assert(card.verifies == 1 && !asked());
	code(L23_SIM_PIN_ON, "9999", NULL, SIEGSM_PIN_WRONG, 2);
	code(L23_SIM_PIN_ON, "1234", NULL, SIEGSM_PIN_OK, 0);
	assert(!card.pin_off && l1_pin_on() == 1);

	/* PIN2, blocked and unblocked: the PIN stays as it is. */
	code(L23_SIM_CHANGE_PIN2, "2222", "3333", SIEGSM_PIN_OK, 0);
	code(L23_SIM_CHANGE_PIN2, "2222", "3333", SIEGSM_PIN_WRONG, 2);
	code(L23_SIM_CHANGE_PIN2, "2222", "3333", SIEGSM_PIN_WRONG, 1);
	code(L23_SIM_CHANGE_PIN2, "2222", "3333", SIEGSM_PIN_BLOCKED, 0);
	code(L23_SIM_CHANGE_PIN2, "3333", "2222", SIEGSM_PIN_BLOCKED, 0);
	assert(!asked() && l1_pin_tries() == 3 && !l1_pin2_tries());
	code(L23_SIM_UNBLOCK_PIN2, "12345678", "4444", SIEGSM_PIN_WRONG, 9);
	code(L23_SIM_UNBLOCK_PIN2, "87654321", "4444", SIEGSM_PIN_OK, 0);
	assert(l1_pin2_tries() == 3 && l1_puk2_tries() == 10 && l1_pin_tries() == 3);
	card.puk2_tries = 1;
	card.tries2 = 0;
	code(L23_SIM_UNBLOCK_PIN2, "12345678", "4444", SIEGSM_PIN_BLOCKED, 0);

	/* The last try of the PIN spent here: the PUK is asked for, as at a start. */
	code(L23_SIM_CHANGE_PIN, "9999", "5678", SIEGSM_PIN_WRONG, 2);
	code(L23_SIM_PIN_OFF, "9999", NULL, SIEGSM_PIN_WRONG, 1);
	code(L23_SIM_CHANGE_PIN, "9999", "5678", SIEGSM_PIN_BLOCKED, 0);
	assert(asked() && !l1_pin_tries() && l1_puk_tries() == 10);
	type_puk("12345678", "5678", SIEGSM_PIN_OK, 0);
	assert(!asked());
	code(L23_SIM_CHANGE_PIN, "5678", "1234", SIEGSM_PIN_OK, 0);
	card.gone = true;
	code(L23_SIM_CHANGE_PIN, "1234", "5678", SIEGSM_PIN_ERROR, 0);
}

/* The files that l23_files.c would read. */
bool l23_sim_service(unsigned service) { return service == 3; }
void l23_sim_update(uint16_t dir, uint16_t file, uint8_t record, const uint8_t *data, size_t n) {
	(void)dir; (void)file; (void)record; (void)data; (void)n;
	abort();
}
static int reread;
void l23_files_again_fdn(void) { reread++; }

/* Fixed dialling switched: PIN2 once on the line, and one event. The PIN goes in only after a reset. */
static void switched(bool on, const char *pin2, int result, int tries) {
	unsigned verifies = card.verifies, sent = card.verifies2, starts = card.starts;
	int events = other.events;

	assert(!osmo_l23_fdn_switch(on, pin2));
	run();
	assert(card.verifies2 == sent + (pin2 && !card.gone) &&
	       card.verifies == verifies + (card.starts != starts && !card.gone));
	assert(other.events == events + 1 && other.code == (on ? L23_SIM_FDN_ON : L23_SIM_FDN_OFF) &&
	       other.result == result && other.tries == tries);
}

static void fixed_dialling(void) {
	insert(3, 10);
	type("1234", SIEGSM_PIN_OK, 0);
	l23_fdn_phonebook(0, true);
	l23_fdn_records_end(-ENOENT, true);
	switched(true, NULL, SIEGSM_PIN_WRONG, 3);
	switched(true, "9999", SIEGSM_PIN_WRONG, 2);
	assert(l1_pin2_tries() == 2 && l1_pin_tries() == 3 && !card.adn_invalid);
	switched(true, "2222", SIEGSM_PIN_OK, 0);
	assert(l1_pin2_tries() == 3 && card.adn_invalid && osmo_l23_fdn_state() == 1);
	switched(false, NULL, SIEGSM_PIN_OK, 0);
	assert(!card.adn_invalid && !osmo_l23_fdn_state());
	/* After a reset the card has forgotten PIN2, and only the PIN goes in again by itself. */
	unsigned sent = card.verifies2;
	lose(0xa4, 1);
	write_loci();
	assert(card.verifies == 2 && card.verifies2 == sent);
	switched(true, NULL, SIEGSM_PIN_WRONG, 3);
	/* No answer to PIN2, which the card has counted: not repeated, and nothing follows it. */
	lose(0x20, 1);
	switched(true, "9999", SIEGSM_PIN_ERROR, 2);
	assert(!card.adn_invalid && !reread);
	/* No answer to the command itself. */
	lose(0x04, 1);
	switched(true, "2222", SIEGSM_PIN_ERROR, 0);
	assert(reread == 1);
	/* The last tries. */
	card.tries2 = 1;
	switched(true, "9999", SIEGSM_PIN_BLOCKED, 0);
	switched(true, "2222", SIEGSM_PIN_BLOCKED, 0);
	assert(!asked() && l1_pin_tries() == 3);
	card.gone = true;
	switched(true, "2222", SIEGSM_PIN_ERROR, 0);
	/* A code and a change don't pass each other. */
	card.gone = false;
	assert(!osmo_l23_fdn_switch(true, "2222"));
	assert(osmo_l23_sim_code(L23_SIM_CHANGE_PIN2, "2222", "3333") == -EBUSY);
	run();
}

int main(void) {
	ms = talloc_zero(NULL, struct osmocom_ms);
	ms->started = true;
	gsm_sim_init(ms);
	gsm_subscr_init(ms);
	ms->settings.sim_type = GSM_SIM_TYPE_L1PHY;
	llist_add(&ms->entity, &ms_list);
	osmo_signal_register_handler(SS_L23_SUBSCR, on_signal, NULL);
	osmo_l23_sim_init();
	pins();
	puks();
	lost();
	codes();
	fixed_dialling();
	return 0;
}
