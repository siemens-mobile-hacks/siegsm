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
#include <siegsm/l23/osmo_l23_sim.h>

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

static struct { int events, result, tries; } pin, puk;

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
	return 0;
}
