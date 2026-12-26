/* SPDX-License-Identifier: MIT */
/*
 * Calls through layer23's built-in MNCC handler (api/osmo_l23_call.h). The mobile app installs
 * mncc_recv_internal() as its MNCC receiver; osmo_l23_call_init(), run from layer2_open() once
 * the app chose it, puts call_recv() in front: it notes what becomes of a call (dialling,
 * alerting, incoming, active, held, ended with its cause) for the telephony service to read,
 * then steps aside to the app's handler, which keeps the call list and talks to CC. The
 * requests (dial, answer, reject, hang up, DTMF) call the app's mncc_*() functions from
 * layer23's own thread, woken by an eventfd like the PIN (l23_sim.c). The app chooses its handler
 * after layer2_open() returned, so the first wake of that eventfd installs the hook.
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/bb/mobile/mncc.h>
#include <osmocom/bb/mobile/mncc_ms.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/select.h>
#include <osmocom/core/timer.h>
#include <osmocom/gsm/protocol/gsm_04_08.h>
#include <osmocom/gsm/protocol/gsm_04_80.h>

#include <siegsm/l23/osmo_l23_call.h>
#include <siegsm/l23/osmo_l23_fdn.h>

enum req_op {
	REQ_DIAL, REQ_DIAL_LIMITED, REQ_DIAL_NO_SIM, REQ_ANSWER, REQ_REJECT, REQ_HANGUP,
	REQ_CLEAR, REQ_DTMF, REQ_HOLD, REQ_RETRIEVE, REQ_JOIN
};

static bool is_dial(uint8_t op) {
	return op == REQ_DIAL || op == REQ_DIAL_LIMITED || op == REQ_DIAL_NO_SIM;
}

struct req {
	uint8_t op;
	bool emergency;
	uint32_t generation;
	char text[L23_NUMBER_MAX + 1];
};

#define QUEUE_LEN 8
/* How long the network may take to answer (EL71 A0E2B8F8, A0E2B970). */
#define HOLD_TIMEOUT_S 10
#define JOIN_TIMEOUT_S 7

static struct req queue[QUEUE_LEN];
static unsigned queue_n;
static int wake_fd = -1;
static struct osmo_fd wake_oftd;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static int (*app_recv)(struct osmocom_ms *ms, int msg_type, void *arg);
static struct l23_call current;
/* The second leg is either an incoming offer or the held party. Keep
 * the active identity until the network confirms the other connection. */
static struct l23_call other;
static uint32_t other_ref;
static bool answer_after_hold, swap_after_hold;
static uint8_t joining, next_invoke;
static struct osmo_timer_list join_timer;
static bool holding; /* a HOLD or RETRIEVE, or both for a swap, waits for the network */
static struct osmo_timer_list hold_timer;

/* Exported by layer23's mnccms.c, absent from mncc_ms.h. */
extern struct gsm_call *get_call_ref(uint32_t ref);
extern uint32_t mncc_dialled_ref(void);
static uint32_t callref;
static bool have_ref;
static bool dial_pending;
static uint32_t generation; /* Changes on each new call, even before CC supplies a reference. */

/* EL71 A09C1914 and A09C19E2. Keep the optional SIM data private to
 * the dialler. Empty, malformed and incomplete records never match. */
static uint8_t sim_ecc[15], device_ecc[4] = {0xff, 0xff, 0xff, 0xff};
static size_t sim_bytes;

void osmo_l23_call_set_sim_ecc(const uint8_t *records, size_t bytes) {
	pthread_mutex_lock(&mutex);
	memset(sim_ecc, 0xff, sizeof(sim_ecc));
	sim_bytes = !records ? 0 : bytes > sizeof(sim_ecc) ? sizeof(sim_ecc) : bytes;
	if (sim_bytes)
		memcpy(sim_ecc, records, sim_bytes);
	pthread_mutex_unlock(&mutex);
}

void osmo_l23_call_set_device_ecc(const uint8_t records[4]) {
	pthread_mutex_lock(&mutex);
	if (records)
		memcpy(device_ecc, records, sizeof(device_ecc));
	else
		memset(device_ecc, 0xff, sizeof(device_ecc));
	pthread_mutex_unlock(&mutex);
}

static bool match_ecc(const char *number, const uint8_t *data, size_t bytes, size_t width) {
	for (; bytes >= width; data += width, bytes -= width) {
		size_t n = 0;
		bool padding = false, valid = true;
		for (size_t i = 0; i < width * 2; i++) {
			int digit = (data[i / 2] >> (4 * (i % 2))) & 15;
			if (digit == 15)
				padding = true;
			else if (padding || digit > 9 || number[n] != '0' + digit) {
				valid = false;
				break;
			} else
				n++;
		}
		if (valid && n && !number[n])
			return true;
	}
	return false;
}

static bool emergency_locked(const char *number) {
	return number && (!strcmp(number, "112") || !strcmp(number, "911") ||
	                  match_ecc(number, sim_ecc, sim_bytes, 3) ||
	                  match_ecc(number, device_ecc, sizeof(device_ecc), 2));
}

bool osmo_l23_call_emergency(const char *number) {
	pthread_mutex_lock(&mutex);
	bool match = emergency_locked(number);
	pthread_mutex_unlock(&mutex);
	return match;
}

static bool busy(void) {
	return current.state != L23_CALL_NONE && current.state != L23_CALL_ENDED;
}
static bool link_lost; /* the calls wait for the radio link to be re-established */

/* A second number may be dialled while the only call is held (3GPP TS 24.010, 5.3). */
static bool held_alone(void) {
	return current.state == L23_CALL_HELD && other.state == L23_CALL_NONE && !holding && !joining &&
	       !link_lost;
}

static bool refused; /* refused_ref is a data call that the app is refusing */
static unsigned refused_ref;

/* Calls that ended here and that CC still clears with the network. The phone is free meanwhile
 * (EL71 A0E2B0E0): nothing that comes for them is for the current call. */
static uint32_t clearing[8];
static unsigned clearing_n;
static bool hangup_pending; /* the only call is about to end: a number may be dialled already */

/* The network has disconnected the call and plays its announcement (progress indicator 8): the
 * call stays ACTIVE, for its audio, with the DISCONNECT's cause. */
static bool announcing(void) {
	return current.state == L23_CALL_ACTIVE && current.cause != 0;
}

static struct osmocom_ms *first_ms(void) {
	if (!ms_list.next || llist_empty(&ms_list))
		return NULL;
	return llist_first_entry(&ms_list, struct osmocom_ms, entity);
}

/* A cell that takes an emergency request: gsm48_rr.c refuses the others. */
static bool camped(const struct osmocom_ms *ms) {
	return ms->cellsel.selected && ms->cellsel.sel_si.si3 &&
	       (ms->cellsel.state == GSM322_C3_CAMPED_NORMALLY ||
	        ms->cellsel.state == GSM322_C7_CAMPED_ANY_CELL);
}

/* MM still has a channel, of a call that has just ended for example: it takes an emergency request
 * on it or keeps it until the channel is released. */
static bool on_channel(const struct osmocom_ms *ms) {
	switch (ms->mmlayer.state) {
	case GSM48_MM_ST_MM_CONN_ACTIVE:
	case GSM48_MM_ST_WAIT_OUT_MM_CONN:
	case GSM48_MM_ST_WAIT_RR_CONN_MM_CON:
	case GSM48_MM_ST_WAIT_NETWORK_CMD:
	case GSM48_MM_ST_RR_CONN_RELEASE_NA:
		return true;
	default:
		return false;
	}
}

/* Check both when queueing and on the Layer23 thread. Without service the cell and the number
 * decide; the network may have refused the card (sim_valid is then false). */
static bool dial_allowed_locked(const struct osmocom_ms *ms, uint8_t op, const char *number) {
	if (!ms || !ms->started || ms->subscr.sim_pin_required)
		return false;
	if (op == REQ_DIAL)
		return ms->subscr.sim_valid;
	if (!on_channel(ms) && (!camped(ms) || ms->mmlayer.state != GSM48_MM_ST_MM_IDLE))
		return false;
	if (op == REQ_DIAL_LIMITED)
		return emergency_locked(number);

	/* EL71 A09C19E2. Never consult EF-ECC without a usable card. */
	static const char *const defaults[] = {"000", "08", "110", "112", "118", "119", "911", "999"};
	if (ms->subscr.sim_valid)
		return false;
	for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++)
		if (!strcmp(number, defaults[i]))
			return true;
	return match_ecc(number, device_ecc, sizeof(device_ecc), 2);
}

/* The other party as the user reads it: "+" or "0-" and the digits, as the app's VTY prints it;
 * "" when the network hid it or sent none. */
static void number_from(char *dst, const struct gsm_mncc_number *n) {
	size_t n_len = strnlen(n->number, sizeof(n->number)), prefix = 0;

	if (n->present || n_len == 0 || n_len > L23_NUMBER_MAX - 2) {
		dst[0] = '\0';
		return;
	}
	if (n->type == 1) {
		dst[0] = '+';
		prefix = 1;
	} else if (n->type == 2) {
		dst[0] = '0';
		dst[1] = '-';
		prefix = 2;
	}
	memcpy(dst + prefix, n->number, n_len + 1);
}

/* The phone's local deadline bounds an unanswered supplementary-service
 * request. Expiry changes neither participant's call state. */
static void join_timeout(void *data) {
	(void)data;
	pthread_mutex_lock(&mutex);
	joining = 0;
	pthread_mutex_unlock(&mutex);
}

static void cancel_join(void) {
	if (joining) {
		osmo_timer_del(&join_timer);
		joining = 0;
	}
}

/* GSM 04.80 ReturnResult may omit the result sequence for a void result.
 * Only accept our one-octet invoke ID on the requesting connection. */
static void join_result(const struct gsm_mncc_facility *facility) {
	const uint8_t *p = (const uint8_t *)facility->info;
	int len = facility->len;

	if (!joining || len < 5 || len > (int)sizeof(facility->info) || p[1] != len - 2 ||
	    p[2] != GSM0480_COMPIDTAG_INVOKE_ID || p[3] != 1 || p[4] != joining)
		return;
	if (p[0] == GSM0480_CTYPE_RETURN_ERROR || p[0] == GSM0480_CTYPE_REJECT) {
		cancel_join();
		return;
	}
	if (p[0] != GSM0480_CTYPE_RETURN_RESULT)
		return;
	if (len != 5 && !(len == 10 && p[5] == GSM_0480_SEQUENCE_TAG && p[6] == 3 &&
	                  p[7] == GSM0480_OPERATION_CODE && p[8] == 1 && p[9] == GSM0480_OP_CODE_BUILD_MPTY))
		return;
	struct gsm_call *peer = get_call_ref(other_ref);
	cancel_join();
	if (peer && other.state == L23_CALL_HELD && current.state == L23_CALL_ACTIVE) {
		peer->hold = false;
		other.state = L23_CALL_ACTIVE;
		generation++;
	}
}

static void hold_done(void) {
	if (holding)
		osmo_timer_del(&hold_timer);
	holding = false;
}

/* What the network confirmed so far stays: both calls go on. */
static void hold_timeout(void *data) {
	(void)data;
	pthread_mutex_lock(&mutex);
	holding = answer_after_hold = swap_after_hold = false;
	pthread_mutex_unlock(&mutex);
	printf("telephony: no answer to hold or retrieve\n");
}

static int hold_request(struct osmocom_ms *ms, int type, uint32_t ref) {
	struct gsm_mncc req = {.callref = ref};

	if (!holding) {
		osmo_timer_setup(&hold_timer, hold_timeout, NULL);
		osmo_timer_schedule(&hold_timer, HOLD_TIMEOUT_S, 0);
		holding = true;
	}
	int rc = mncc_tx_to_cc(ms, type, &req);
	if (rc < 0) {
		pthread_mutex_lock(&mutex);
		hold_done();
		answer_after_hold = swap_after_hold = false;
		pthread_mutex_unlock(&mutex);
	}
	return rc;
}

static void clear_other(void) {
	cancel_join();
	hold_done();
	other = (struct l23_call){0};
	answer_after_hold = swap_after_hold = false;
	generation++;
}

static void switch_party(void) {
	struct l23_call old = current;
	uint32_t ref = callref;

	current = other;
	callref = other_ref;
	have_ref = true;
	other = old;
	other.cause = 0;
	other_ref = ref;
	answer_after_hold = swap_after_hold = false;
	generation++;
}

static bool speech_channel(const struct osmocom_ms *ms) {
	uint8_t mode = ms->rrlayer.cd_now.mode;

	return mode == GSM48_CMODE_SPEECH_V1 || mode == GSM48_CMODE_SPEECH_EFR ||
	       mode == GSM48_CMODE_SPEECH_AMR;
}

/* Progress indicator 8, in-band information, with a speech channel to hear it on. */
static bool network_sound(const struct osmocom_ms *ms, const struct gsm_mncc *data) {
	return (data->fields & MNCC_F_PROGRESS) && data->progress.descr == 8 && speech_channel(ms);
}

/* EL71 A0F0033A and A0D9DE98: the announcement is heard until the user or the network releases
 * the call, without a limit of the phone's own. A call without a speech channel, on hold or in
 * a conference is released at once. So is one with a second caller waiting, who then rings. */
static bool announcement(const struct osmocom_ms *ms, const struct gsm_mncc *data) {
	return network_sound(ms, data) && data->callref == callref &&
	       other.state == L23_CALL_NONE && current.state != L23_CALL_HELD && busy();
}

/* The app refuses data and fax calls; the phone must not ring for them. */
static bool speech_offer(const struct gsm_mncc *data) {
	return !(data->fields & MNCC_F_BEARER_CAP) || data->bearer_cap.transfer == GSM48_BCAP_ITCAP_SPEECH;
}

static bool released(int msg_type) {
	return msg_type == MNCC_REL_IND || msg_type == MNCC_REL_CNF || msg_type == MNCC_REJ_IND;
}

static bool for_cleared_call(int msg_type, uint32_t ref) {
	unsigned i = 0;

	while (i < clearing_n && clearing[i] != ref)
		i++;
	if (i == clearing_n)
		return false;
	if (released(msg_type))
		clearing[i] = clearing[--clearing_n];
	return true;
}

static void release(struct osmocom_ms *ms, uint32_t ref) {
	struct gsm_mncc rel = {.callref = ref};

	mncc_set_cause(&rel, GSM48_CAUSE_LOC_USER, GSM48_CC_CAUSE_NORM_CALL_CLEAR);
	mncc_tx_to_cc(ms, MNCC_REL_REQ, &rel);
}

/* The app would list the call until the network released it, and refuse others: it is told at once. */
static void clear_call(struct osmocom_ms *ms, uint32_t ref, int request, int cause) {
	struct gsm_mncc rel = {.callref = ref};

	pthread_mutex_lock(&mutex);
	if (clearing_n == sizeof(clearing) / sizeof(clearing[0]))
		memmove(clearing, clearing + 1, --clearing_n * sizeof(clearing[0]));
	clearing[clearing_n++] = ref;
	pthread_mutex_unlock(&mutex);
	mncc_set_cause(&rel, GSM48_CAUSE_LOC_USER, cause);
	mncc_tx_to_cc(ms, request, &rel);
	if (app_recv)
		app_recv(ms, MNCC_REL_IND, &rel);
}

static int call_recv(struct osmocom_ms *ms, int msg_type, void *arg) {
	struct gsm_mncc *data = arg;
	uint8_t cause = data->cause.value;

	bool answer = false, retrieve = false;
	uint32_t retrieve_ref = 0;

	pthread_mutex_lock(&mutex);
	if (for_cleared_call(msg_type, data->callref)) {
		pthread_mutex_unlock(&mutex);
		if (msg_type == MNCC_DISC_IND) /* it crossed our own */
			release(ms, data->callref);
		return 0;
	}
	if (msg_type == L23_MNCC_LINK_LOST || msg_type == L23_MNCC_LINK_BACK) {
		link_lost = msg_type == L23_MNCC_LINK_LOST && busy();
		/* Their answers were lost too. */
		cancel_join();
		hold_done();
		answer_after_hold = swap_after_hold = false;
		pthread_mutex_unlock(&mutex);
		printf("telephony: call %s\n", msg_type == L23_MNCC_LINK_LOST ? "lost its radio link" : "re-established");
		return 0;
	}
	/* The app releases a disconnected call by itself unless it sees the progress indicator. */
	if (msg_type == MNCC_DISC_IND && !announcement(ms, data))
		data->fields &= ~MNCC_F_PROGRESS;
	if (msg_type == MNCC_SETUP_IND && !speech_offer(data)) {
		refused = true;
		refused_ref = data->callref;
	}
	if (refused && data->callref == refused_ref) {
		if (msg_type == MNCC_REL_CNF || msg_type == MNCC_REL_IND)
			refused = false;
		goto forward;
	}
	if (msg_type == MNCC_SETUP_IND && busy()) {
		/* The internal MNCC handler sends USER BUSY when cw is clear. */
		ms->settings.cw = have_ref && data->callref != callref &&
		                  (current.state == L23_CALL_ACTIVE || current.state == L23_CALL_HELD) &&
		                  other.state == L23_CALL_NONE;
		if (ms->settings.cw) {
			other = (struct l23_call){.state = L23_CALL_INCOMING, .dir = 1};
			other_ref = data->callref;
			number_from(other.number, &data->calling);
			generation++;
		}
		goto forward;
	}
	if (other.state && data->callref == other_ref) {
		switch (msg_type) {
		case MNCC_RETRIEVE_REJ:
			hold_done();
			break;
		case MNCC_SETUP_COMPL_IND:
		case MNCC_RETRIEVE_CNF:
			hold_done();
			if (current.state == L23_CALL_HELD &&
			    other.state == (msg_type == MNCC_SETUP_COMPL_IND ? L23_CALL_INCOMING : L23_CALL_HELD)) {
				switch_party();
				current.state = L23_CALL_ACTIVE;
			}
			break;
		case MNCC_DISC_IND:
		case MNCC_REL_IND:
		case MNCC_REL_CNF:
		case MNCC_REJ_IND:
			clear_other();
			break;
		}
		goto forward;
	}
	if (have_ref && data->callref != callref && msg_type != MNCC_SETUP_IND)
		goto forward;
	/* The last of the call before: the app lists the dialled call and has dropped that one. */
	if (!have_ref && current.state == L23_CALL_DIALING && !get_call_ref(data->callref))
		goto forward;
	if (other.state && (msg_type == MNCC_DISC_IND || msg_type == MNCC_REL_IND ||
	    msg_type == MNCC_REL_CNF || msg_type == MNCC_REJ_IND)) {
		bool unanswered = current.state == L23_CALL_DIALING || current.state == L23_CALL_ALERTING;

		switch_party();
		clear_other();
		if (unanswered) /* why the second number wasn't reached, until the held call goes on */
			current.cause = cause ? cause : GSM48_CC_CAUSE_NORM_CALL_CLEAR;
		goto forward;
	}
	switch (msg_type) {
	case MNCC_SETUP_IND:
		hold_done();
		generation++;
		have_ref = true;
		callref = data->callref;
		current.state = L23_CALL_INCOMING;
		current.dir = 1;
		current.cause = current.inband = 0;
		number_from(current.number, &data->calling);
		break;
	case MNCC_CALL_PROC_IND:
		if (current.state == L23_CALL_DIALING) {
			have_ref = true;
			callref = data->callref;
		}
		break;
	case MNCC_ALERT_IND:
		have_ref = true;
		callref = data->callref;
		if (current.state != L23_CALL_INCOMING) {
			current.state = L23_CALL_ALERTING;
			current.inband = network_sound(ms, data);
		}
		break;
	case MNCC_SETUP_COMPL_IND: /* Incoming CONNECT ACKNOWLEDGE. */
		if (current.state == L23_CALL_INCOMING) {
			current.state = L23_CALL_ACTIVE;
			current.cause = 0;
		}
		break;
	case MNCC_SETUP_CNF:
		have_ref = true;
		callref = data->callref;
		current.state = L23_CALL_ACTIVE;
		current.cause = 0;
		if (current.number[0] == '\0' && (data->fields & MNCC_F_CONNECTED))
			number_from(current.number, &data->connected);
		break;
	case MNCC_FACILITY_IND:
		join_result(&data->facility);
		break;
	case MNCC_START_DTMF_RSP:
	case MNCC_STOP_DTMF_RSP:
	case MNCC_START_DTMF_REJ:
		/* Never log the digit. */
		printf("telephony: dtmf %s\n", msg_type == MNCC_START_DTMF_RSP ? "start" :
		        msg_type == MNCC_STOP_DTMF_RSP ? "stop" : "rejected");
		break;
	case MNCC_HOLD_CNF:
	case MNCC_HOLD_IND:
		if (current.state == L23_CALL_ACTIVE) {
			current.state = L23_CALL_HELD;
			answer = answer_after_hold && other.state == L23_CALL_INCOMING;
			retrieve = swap_after_hold && other.state == L23_CALL_HELD;
			retrieve_ref = other_ref;
		}
		/* A swap has one limit for both of its steps. */
		if (!retrieve)
			hold_done();
		answer_after_hold = swap_after_hold = false;
		break;
	case MNCC_RETRIEVE_REJ:
	case MNCC_HOLD_REJ:
		hold_done();
		answer_after_hold = swap_after_hold = false;
		break;
	case MNCC_RETRIEVE_CNF:
	case MNCC_RETRIEVE_IND:
		hold_done();
		if (current.state == L23_CALL_HELD) {
			current.state = L23_CALL_ACTIVE;
			current.cause = 0;
		}
		break;
	case MNCC_DISC_IND:
		hold_done();
		if (busy()) {
			bool heard = data->fields & MNCC_F_PROGRESS;
			current.state = heard ? L23_CALL_ACTIVE : L23_CALL_ENDED;
			current.cause = heard && !cause ? GSM48_CC_CAUSE_NORM_CALL_CLEAR : cause;
		}
		break;
	case MNCC_REL_IND:
	case MNCC_REL_CNF:
	case MNCC_REJ_IND:
		hold_done();
		if (busy()) {
			if (!announcing())
				current.cause = cause;
			current.state = L23_CALL_ENDED;
		} else if (current.state == L23_CALL_ENDED && current.cause == 0) {
			current.cause = cause;
		}
		break;
	default:
		break;
	}
forward:
	if (!busy())
		link_lost = false;
	pthread_mutex_unlock(&mutex);
	/* mncc_answer checks the MNCC list. Its HOLD_CNF must run first. */
	int result = app_recv ? app_recv(ms, msg_type, arg) : 0;
	if (answer)
		mncc_answer(ms);
	else if (retrieve)
		hold_request(ms, MNCC_RETRIEVE_REQ, retrieve_ref);
	return result;
}

/* The current call is over for the user; the other one, if any, takes its place. */
static void end_current(struct osmocom_ms *ms) {
	bool unanswered = current.state == L23_CALL_DIALING || current.state == L23_CALL_ALERTING;
	/* CC takes only RELEASE after the network's DISCONNECT, and before the SETUP went out. */
	bool disconnect = have_ref && !announcing();

	clear_call(ms, have_ref ? callref : mncc_dialled_ref(), disconnect ? MNCC_DISC_REQ : MNCC_REL_REQ,
	        GSM48_CC_CAUSE_NORM_CALL_CLEAR);
	pthread_mutex_lock(&mutex);
	cancel_join();
	hold_done();
	answer_after_hold = swap_after_hold = false;
	if (other.state) {
		switch_party();
		clear_other();
		if (unanswered) /* as after a second number that wasn't reached */
			current.cause = GSM48_CC_CAUSE_NORM_CALL_CLEAR;
	} else {
		current.state = L23_CALL_ENDED;
		if (!current.cause)
			current.cause = GSM48_CC_CAUSE_NORM_CALL_CLEAR;
		link_lost = false;
	}
	pthread_mutex_unlock(&mutex);
}

static void run_request(const struct req *r) {
	struct osmocom_ms *ms = first_ms();
	struct gsm_mncc rel;

	if (!ms)
		return;
	/* A queued key must not reach a subsequent call. The layer23 thread
	 * alone changes the call state, including while dispatching requests. */
	if (r->generation != generation)
		return;
	switch (r->op) {
	case REQ_DIAL:
	case REQ_DIAL_LIMITED:
	case REQ_DIAL_NO_SIM:
		/* A card change while queued must never reclassify a dial request. */
		pthread_mutex_lock(&mutex);
		bool allowed = dial_allowed_locked(ms, r->op, r->text) && (!busy() || held_alone()) &&
		               (r->op != REQ_DIAL || r->emergency == emergency_locked(r->text)) &&
		               (r->emergency || osmo_l23_fdn_check(r->text) == 0);
		pthread_mutex_unlock(&mutex);
		if (!allowed)
			return;
		/* The new call doesn't wait for the ones before (EL71 A0EF2CD8). */
		for (unsigned i = clearing_n; i-- > 0;)
			release(ms, clearing[i]);
		if (mncc_call(ms, r->emergency ? "emerg" : r->text, GSM_CALL_T_VOICE) == 0) {
			pthread_mutex_lock(&mutex);
			generation++;
			if (current.state == L23_CALL_HELD) {
				other = current;
				other.cause = 0;
				other_ref = callref;
			}
			have_ref = false;
			current.state = L23_CALL_DIALING;
			current.dir = 0;
			current.cause = current.inband = 0;
			memcpy(current.number, r->text, sizeof(current.number));
			pthread_mutex_unlock(&mutex);
		}
		break;
	case REQ_ANSWER:
		if (announcing())
			end_current(ms);
		if (other.state == L23_CALL_INCOMING && current.state == L23_CALL_ACTIVE) {
			if (holding)
				break;
			answer_after_hold = true;
			hold_request(ms, MNCC_HOLD_REQ, callref);
		} else if (current.state == L23_CALL_INCOMING || other.state == L23_CALL_INCOMING) {
			mncc_answer(ms);
		}
		break;
	case REQ_REJECT:
		if (other.state == L23_CALL_INCOMING) {
			clear_call(ms, other_ref, MNCC_REL_REQ, GSM48_CC_CAUSE_USER_BUSY);
			pthread_mutex_lock(&mutex);
			clear_other();
			pthread_mutex_unlock(&mutex);
		} else if (have_ref && current.state == L23_CALL_INCOMING) {
			clear_call(ms, callref, MNCC_REL_REQ, GSM48_CC_CAUSE_USER_BUSY);
			pthread_mutex_lock(&mutex);
			current.state = L23_CALL_NONE;
			current.cause = 0;
			pthread_mutex_unlock(&mutex);
		}
		break;
	case REQ_JOIN: {
		pthread_mutex_lock(&mutex);
		if (joining || holding || current.state != L23_CALL_ACTIVE || other.state != L23_CALL_HELD) {
			pthread_mutex_unlock(&mutex);
			break;
		}
		next_invoke = next_invoke % 127u + 1u;
		joining = next_invoke;
		osmo_timer_setup(&join_timer, join_timeout, NULL);
		osmo_timer_schedule(&join_timer, JOIN_TIMEOUT_S, 0);
		pthread_mutex_unlock(&mutex);
		const uint8_t component[] = {GSM0480_CTYPE_INVOKE, 6,
		        GSM0480_COMPIDTAG_INVOKE_ID, 1, joining,
		        GSM0480_OPERATION_CODE, 1, GSM0480_OP_CODE_BUILD_MPTY};
		memset(&rel, 0, sizeof(rel));
		rel.callref = callref;
		rel.fields = MNCC_F_FACILITY;
		rel.facility.len = sizeof(component);
		memcpy(rel.facility.info, component, sizeof(component));
		if (mncc_tx_to_cc(ms, MNCC_FACILITY_REQ, &rel) < 0) {
			pthread_mutex_lock(&mutex);
			cancel_join();
			pthread_mutex_unlock(&mutex);
		}
		break;
	}
	case REQ_HANGUP:
		if (!busy())
			break;
		if (other.state == L23_CALL_ACTIVE || (link_lost && other.state)) {
			clear_call(ms, other_ref, MNCC_DISC_REQ, GSM48_CC_CAUSE_NORM_CALL_CLEAR);
			pthread_mutex_lock(&mutex);
			clear_other();
			pthread_mutex_unlock(&mutex);
		}
		end_current(ms);
		break;
	case REQ_HOLD:
	case REQ_RETRIEVE:
		if (joining || holding || other.state == L23_CALL_ACTIVE || announcing())
			break;
		if (current.state != (r->op == REQ_HOLD ? L23_CALL_ACTIVE : L23_CALL_HELD))
			break;
		swap_after_hold = r->op == REQ_HOLD && other.state == L23_CALL_HELD;
		hold_request(ms, r->op == REQ_HOLD ? MNCC_HOLD_REQ : MNCC_RETRIEVE_REQ, callref);
		break;
	case REQ_CLEAR:
		pthread_mutex_lock(&mutex);
		if (current.state == L23_CALL_ENDED) {
			current.state = L23_CALL_NONE;
			current.cause = 0;
		}
		pthread_mutex_unlock(&mutex);
		break;
	case REQ_DTMF: {
		char digits[sizeof(r->text)];

		memcpy(digits, r->text, sizeof(digits));
		if (current.state == L23_CALL_ACTIVE && !announcing())
			mncc_dtmf(ms, digits);
		break;
	}
	}
}

/* The app's handler, chosen in mobile_init() after layer2_open() returned; in front of it ours.
 * Runs in layer23's thread, so the swap never races the select loop. */
static void hook_install(void) {
	struct osmocom_ms *ms = first_ms();

	if (!ms)
		return;
	pthread_mutex_lock(&mutex);
	if (!app_recv && ms->mncc_entity.mncc_recv && ms->mncc_entity.mncc_recv != call_recv) {
		app_recv = ms->mncc_entity.mncc_recv;
		ms->mncc_entity.mncc_recv = call_recv;
	}
	pthread_mutex_unlock(&mutex);
}

static int wake_read(struct osmo_fd *ofd, unsigned int what) {
	eventfd_t count;
	struct req r;
	bool have = false;

	(void)what;
	if (eventfd_read(ofd->fd, &count) != 0)
		return 0;
	pthread_mutex_lock(&mutex);
	if (queue_n > 0) {
		r = queue[0];
		memmove(queue, queue + 1, (queue_n - 1) * sizeof(queue[0]));
		queue_n--;
		have = true;
	}
	pthread_mutex_unlock(&mutex);
	hook_install();
	if (have) {
		run_request(&r);
		pthread_mutex_lock(&mutex);
		if (is_dial(r.op))
			dial_pending = false;
		else if (r.op == REQ_HANGUP)
			hangup_pending = false;
		pthread_mutex_unlock(&mutex);
	}
	return 0;
}

void osmo_l23_call_init(void) {
	int fd;

	if (wake_fd >= 0)
		return;
	/* wake_read consumes one request. Preserve the other pending wakeups. */
	fd = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
	if (fd < 0)
		return;
	osmo_fd_setup(&wake_oftd, fd, OSMO_FD_READ, wake_read, NULL, 0);
	if (osmo_fd_register(&wake_oftd) != 0) {
		close(fd);
		wake_oftd.fd = -1;
		return;
	}
	wake_fd = fd;
	/* The first wake installs the hook, once mobile_init() has chosen the app's handler. */
	eventfd_write(fd, 1);
}

int osmo_l23_call_status(struct l23_call *out) {
	int ret = -ENOTCONN;

	pthread_mutex_lock(&mutex);
	if (app_recv) {
		*out = current;
		if (link_lost) {
			out->state = L23_CALL_LOST;
			out->cause = 0;
		} else if (other.state == L23_CALL_INCOMING) {
			*out = other;
			out->state = current.state == L23_CALL_HELD ? L23_CALL_WAITING_HELD : L23_CALL_WAITING;
		} else if (other.state == L23_CALL_HELD && current.state == L23_CALL_ACTIVE) {
			out->state = joining ? L23_CALL_JOINING : L23_CALL_TWO;
		} else if (other.state == L23_CALL_HELD && current.state == L23_CALL_DIALING) {
			out->state = L23_CALL_DIALING_HELD;
		} else if (other.state == L23_CALL_HELD && current.state == L23_CALL_ALERTING) {
			out->state = L23_CALL_ALERTING_HELD;
		} else if (other.state == L23_CALL_ACTIVE) {
			out->state = L23_CALL_CONFERENCE;
		}
		ret = 0;
	}
	pthread_mutex_unlock(&mutex);
	return ret;
}

static int submit(uint8_t op, const char *text) {
	int ret = -ENOTCONN;

	if (wake_fd < 0)
		return -ENOTCONN;
	pthread_mutex_lock(&mutex);
	if (is_dial(op) && !dial_allowed_locked(first_ms(), op, text)) {
		ret = -ENETUNREACH;
	} else if ((link_lost && (op == REQ_JOIN || op == REQ_HOLD || op == REQ_RETRIEVE || op == REQ_DTMF)) ||
	    (op == REQ_JOIN && (current.state != L23_CALL_ACTIVE || other.state != L23_CALL_HELD)) ||
	    (op == REQ_HOLD && other.state == L23_CALL_ACTIVE) ||
	    ((op == REQ_HOLD || op == REQ_DTMF) &&
	     (current.state != L23_CALL_ACTIVE || other.state == L23_CALL_INCOMING || announcing())) ||
	    (op == REQ_RETRIEVE && current.state != L23_CALL_HELD)) {
		ret = -EINVAL;
	} else if (((joining || holding) && (op == REQ_JOIN || op == REQ_HOLD || op == REQ_RETRIEVE)) ||
	           queue_n >= QUEUE_LEN ||
	           (is_dial(op) && ((busy() && !held_alone() && !hangup_pending) || dial_pending))) {
		ret = -EBUSY;
	} else if (op == REQ_DIAL && !emergency_locked(text) && (ret = osmo_l23_fdn_check(text)) != 0) {
		/* -EACCES, or -EAGAIN */
	} else {
		queue[queue_n].op = op;
		queue[queue_n].emergency = is_dial(op) && (op != REQ_DIAL || emergency_locked(text));
		queue[queue_n].generation = generation;
		if (text)
			memcpy(queue[queue_n].text, text, strnlen(text, L23_NUMBER_MAX) + 1);
		else
			queue[queue_n].text[0] = '\0';
		queue_n++;
		ret = eventfd_write(wake_fd, 1) == 0 ? 0 : -EIO;
		if (ret != 0)
			queue_n--;
		else if (is_dial(op))
			dial_pending = true;
		else if (op == REQ_HANGUP)
			hangup_pending = other.state == L23_CALL_NONE;
	}
	pthread_mutex_unlock(&mutex);
	return ret;
}

static int dial(uint8_t op, const char *number) {
	size_t n = strlen(number);

	if (n == 0 || n > L23_NUMBER_MAX || strspn(number, "0123456789+*# ") != n)
		return -EINVAL;
	return submit(op, number);
}

int osmo_l23_call_dial(const char *number) {
	return dial(REQ_DIAL, number);
}

int osmo_l23_call_dial_limited(const char *number) {
	return dial(REQ_DIAL_LIMITED, number);
}

int osmo_l23_call_dial_no_sim(const char *number) {
	return dial(REQ_DIAL_NO_SIM, number);
}

int osmo_l23_call_answer(void) {
	return submit(REQ_ANSWER, NULL);
}

int osmo_l23_call_hangup(void) {
	return submit(REQ_HANGUP, NULL);
}

int osmo_l23_call_reject(void) {
	return submit(REQ_REJECT, NULL);
}

int osmo_l23_call_clear(void) {
	return submit(REQ_CLEAR, NULL);
}

int osmo_l23_call_dtmf(const char *digits) {
	size_t n = strlen(digits);

	if (n == 0 || n > 31 || strspn(digits, "0123456789*#") != n)
		return -EINVAL;
	return submit(REQ_DTMF, digits);
}

int osmo_l23_call_hold(void) {
	return submit(REQ_HOLD, NULL);
}

int osmo_l23_call_retrieve(void) {
	return submit(REQ_RETRIEVE, NULL);
}

int osmo_l23_call_join(void) {
	return submit(REQ_JOIN, NULL);
}
