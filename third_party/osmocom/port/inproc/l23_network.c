/* SPDX-License-Identifier: MIT */
/*
 * The user's choice of a network (include/siegsm/l23/osmo_l23_network.h) with gsm322.c's manual mode.
 * That mode waits for the user after a search and after a failure, with emergency calls only. Here
 * nobody may be there to answer, so every way out of a search or a try that has no registration at its
 * end goes back to the mode and the network from before. A chosen network that only went out of
 * coverage stays chosen: gsm322.c looks for it again.
 */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/bb/mobile/gsm48_rr.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/select.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/timer.h>
#include <osmocom/core/utils.h>
#include <osmocom/gsm/gsm23003.h>

#include <siegsm/l23/osmo_l23_network.h>

#include "l23_names.h"
#include "l23_network.h"

#define TICK_MS  250
#define SEARCH_S 300
#define TRY_S    180
#define WAIT_S   15 /* more than T3240, for a channel the network is slow to release */

/* l23_gprs.c: a packet transfer or access ends, for another cell. */
__attribute__((weak)) void osmo_l23_gprs_leave_channel(struct osmocom_ms *ms);

enum op { OP_NONE, OP_SEARCH, OP_CHOOSE, OP_AUTOMATIC, OP_CANCEL };

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
/* under the mutex */
static struct {
	uint8_t op;
	struct osmo_plmn_id plmn;
} request;
static struct l23_network_choice choice;
static struct l23_network found[L23_NETWORKS];

static void (*volatile changed_cb)(void);
static int wake_fd = -1;
static struct osmo_fd wake_oftd;

/* layer23's thread only */
static struct osmo_timer_list timer;
static uint8_t phase; /* L23_NETWORK_IDLE, _SEARCHING, _LIST or _TRYING */
static unsigned ticks;
static struct {
	bool manual;
	struct osmo_plmn_id plmn;
} before;
static struct osmo_plmn_id trying;
static uint8_t later; /* OP_SEARCH or OP_CHOOSE until the channel is released */
static struct osmo_plmn_id later_plmn;
/* The way back to the choice from before, which a call holds up */
static struct {
	bool due, manual;
	unsigned wait; /* ticks for the call's channel */
} way_back;

static struct osmocom_ms *first_ms(void) {
	if (!ms_list.next || llist_empty(&ms_list))
		return NULL;
	return llist_first_entry(&ms_list, struct osmocom_ms, entity);
}

static uint8_t bars(int level) {
	int dbm = level - 110;

	return dbm >= -75 ? 4 : dbm >= -85 ? 3 : dbm >= -95 ? 2 : dbm >= -105 ? 1 : 0;
}

static void describe(const struct osmo_plmn_id *plmn, struct l23_network *out) {
	memset(out, 0, sizeof(*out));
	out->mcc = plmn->mcc;
	out->mnc = plmn->mnc;
	out->three_digits = plmn->mnc_3_digits;
	l23_network_name(plmn, 0, false, out->name, sizeof(out->name));
}

static void tell(uint8_t state, bool manual) {
	struct l23_network last = {0};
	void (*cb)(void) = changed_cb;

	if (state >= L23_NETWORK_TRYING && state != L23_NETWORK_NONE && trying.mcc)
		describe(&trying, &last);
	pthread_mutex_lock(&mutex);
	choice.state = state;
	choice.manual = manual;
	choice.last = last;
	pthread_mutex_unlock(&mutex);
	if (cb)
		cb();
}

static void send(struct osmocom_ms *ms, int type, const struct osmo_plmn_id *plmn) {
	struct msgb *msg = gsm322_msgb_alloc(type);

	if (!msg)
		return;
	if (plmn)
		((struct gsm322_msg *)msg->data)->plmn = *plmn;
	gsm322_plmn_sendmsg(ms, msg);
}

static bool idle(const struct osmocom_ms *ms) {
	return ms->rrlayer.state == GSM48_RR_ST_IDLE && ms->mmlayer.state == GSM48_MM_ST_MM_IDLE &&
	       ms->cellsel.state != GSM322_CONNECTED_MODE_1 && ms->cellsel.state != GSM322_CONNECTED_MODE_2;
}

static bool in_call(const struct osmocom_ms *ms) {
	const struct gsm48_mm_conn *conn;

	llist_for_each_entry(conn, &ms->mmlayer.mm_conn, list) {
		if (conn->protocol == GSM48_PDISC_CC)
			return true;
	}
	return false;
}

/* gsm322.c has nothing left to take up. */
static bool settled(const struct osmocom_ms *ms) {
	return llist_empty(&ms->plmn.event_queue) && llist_empty(&ms->cellsel.event_queue);
}

/* The state in which gsm322.c takes a search or a choice. */
static void manual_mode(struct osmocom_ms *ms) {
	if (ms->settings.plmn_mode != PLMN_MODE_MANUAL) {
		osmo_timer_del(&ms->plmn.timer);
		ms->settings.plmn_mode = PLMN_MODE_MANUAL;
		ms->plmn.state = GSM322_M3_NOT_ON_PLMN;
	}
}

static void automatic_mode(struct osmocom_ms *ms) {
	if (ms->settings.plmn_mode != PLMN_MODE_MANUAL)
		return;
	send(ms, GSM322_EVENT_SEL_AUTO, NULL);
	/* What gsm322.c does with the event, once it comes to it: for tell() already. */
	ms->plmn.state = GSM322_M3_NOT_ON_PLMN;
}

static bool chosen(const struct osmocom_ms *ms) {
	return way_back.due ? way_back.manual : ms->settings.plmn_mode == PLMN_MODE_MANUAL;
}

/* gsm322.c looks for a new network's cell at once, whatever the phone does. A call would lose its cell
 * with that, and one that waits for its re-establishment the search for one; its connection stays in
 * MM's list all the time. */
static bool keeps_cell(const struct osmocom_ms *ms) {
	if (in_call(ms)) {
		way_back.wait = WAIT_S * 1000 / TICK_MS;
		return true;
	}
	if (idle(ms) || !way_back.wait)
		return false;
	way_back.wait--;
	return true;
}

static void go(uint8_t next) {
	phase = next;
	ticks = 0;
	if (next == L23_NETWORK_IDLE && !way_back.due)
		osmo_timer_del(&timer);
	else
		osmo_timer_schedule(&timer, 0, TICK_MS * 1000);
}

static void go_back(struct osmocom_ms *ms) {
	way_back.due = false;
	go(L23_NETWORK_IDLE);
	if (way_back.manual && ms->subscr.sim_valid) {
		manual_mode(ms);
		send(ms, GSM322_EVENT_CHOOSE_PLMN, &before.plmn);
	} else {
		automatic_mode(ms);
	}
	LOGP(DPLMN, LOGL_NOTICE, "Back to the %s choice of the network\n", way_back.manual ? "last" : "automatic");
}

/* Ends a search, a list or a try without a registration. */
static void back(struct osmocom_ms *ms, uint8_t state) {
	way_back.manual = before.manual && before.plmn.mcc && (phase != L23_NETWORK_TRYING ||
	                                                       osmo_plmn_cmp(&before.plmn, &trying) != 0);
	way_back.due = true;
	way_back.wait = 0;
	if (keeps_cell(ms))
		go(L23_NETWORK_IDLE);
	else
		go_back(ms);
	tell(state, way_back.manual);
}

/* The network said no to this SIM, for itself or for the area here. */
static bool refused(struct osmocom_ms *ms, const struct osmo_plmn_id *plmn) {
	struct gsm322_la_list *la;

	if (gsm_subscr_is_forbidden_plmn(&ms->subscr, plmn))
		return true;
	llist_for_each_entry(la, &ms->plmn.forbidden_la, entry) {
		if (!osmo_plmn_cmp(&la->lai.plmn, plmn))
			return true;
	}
	return false;
}

static unsigned collect(struct osmocom_ms *ms) {
	struct gsm322_plmn_list *entry;
	unsigned n = 0;

	llist_for_each_entry(entry, &ms->plmn.sorted_plmn, entry) {
		struct l23_network network;

		if (n == L23_NETWORKS)
			break;
		describe(&entry->plmn, &network);
		network.signal = bars(entry->rxlev);
		network.forbidden = entry->cause != 0 || refused(ms, &entry->plmn);
		pthread_mutex_lock(&mutex);
		found[n++] = network;
		pthread_mutex_unlock(&mutex);
	}
	pthread_mutex_lock(&mutex);
	choice.found = (uint8_t)n;
	pthread_mutex_unlock(&mutex);
	return n;
}

static void searching(struct osmocom_ms *ms) {
	if (settled(ms) && ms->cellsel.state != GSM322_PLMN_SEARCH) {
		unsigned n = collect(ms);

		LOGP(DPLMN, LOGL_NOTICE, "The search found %u networks\n", n);
		if (n) {
			go(L23_NETWORK_LIST);
			tell(L23_NETWORK_LIST, before.manual);
		} else {
			back(ms, L23_NETWORK_NONE);
		}
	} else if (ticks > SEARCH_S * 1000 / TICK_MS) {
		back(ms, L23_NETWORK_NONE);
	}
}

static void trying_one(struct osmocom_ms *ms) {
	if (settled(ms) && ms->plmn.state == GSM322_M2_ON_PLMN) {
		go(L23_NETWORK_IDLE);
		tell(L23_NETWORK_CHOSEN, true);
	} else if ((settled(ms) && ms->plmn.state == GSM322_M3_NOT_ON_PLMN) || ticks > TRY_S * 1000 / TICK_MS) {
		back(ms, refused(ms, &trying) ? L23_NETWORK_REFUSED : L23_NETWORK_NOT_FOUND);
	}
}

static void run(uint8_t op, const struct osmo_plmn_id *plmn);

static void tick(void *data) {
	struct osmocom_ms *ms = first_ms();

	(void)data;
	ticks++;
	osmo_timer_schedule(&timer, 0, TICK_MS * 1000);
	if (!ms || !ms->subscr.sim_valid) {
		later = OP_NONE;
		way_back.due = false;
		go(L23_NETWORK_IDLE);
		if (ms)
			automatic_mode(ms);
		tell(L23_NETWORK_NO_SIM, false);
	} else if (later) {
		run(later, &later_plmn);
	} else if (phase == L23_NETWORK_IDLE) {
		if (!keeps_cell(ms))
			go_back(ms);
	} else if (phase == L23_NETWORK_SEARCHING) {
		searching(ms);
	} else if (phase == L23_NETWORK_TRYING) {
		trying_one(ms);
	} else if (ticks > L23_NETWORK_LIST_S * 1000 / TICK_MS) {
		back(ms, L23_NETWORK_IDLE);
	}
}

static void forget_list(struct osmocom_ms *ms) {
	struct gsm322_plmn_list *entry, *next;

	llist_for_each_entry_safe(entry, next, &ms->plmn.sorted_plmn, entry) {
		llist_del(&entry->entry);
		talloc_free(entry);
	}
	pthread_mutex_lock(&mutex);
	choice.found = 0;
	pthread_mutex_unlock(&mutex);
}

static void remember(const struct osmocom_ms *ms) {
	if (phase != L23_NETWORK_IDLE)
		return;
	before.manual = chosen(ms);
	if (!way_back.due)
		before.plmn = ms->plmn.plmn;
	way_back.due = false;
}

static void run(uint8_t op, const struct osmo_plmn_id *plmn) {
	struct osmocom_ms *ms = first_ms();

	if (!ms) {
		tell(L23_NETWORK_NO_SIM, false);
		return;
	}
	if (later && (op == OP_CANCEL || op == OP_AUTOMATIC)) {
		later = OP_NONE;
		go(phase);
	}
	if (op == OP_CANCEL) {
		if (phase != L23_NETWORK_IDLE)
			back(ms, L23_NETWORK_IDLE);
		else if (choice.state == L23_NETWORK_SEARCHING) /* before the search was taken up */
			tell(L23_NETWORK_IDLE, chosen(ms));
		return;
	}
	if (op == OP_AUTOMATIC) {
		before.manual = false;
		back(ms, L23_NETWORK_IDLE);
		return;
	}
	if (!ms->subscr.sim_valid) {
		tell(L23_NETWORK_NO_SIM, chosen(ms));
		return;
	}
	if (!idle(ms) && !in_call(ms) && (later != op || ticks <= WAIT_S * 1000 / TICK_MS)) {
		osmo_timer_schedule(&timer, 0, TICK_MS * 1000);
		later_plmn = *plmn;
		if (later == op)
			return;
		later = op;
		ticks = 0;
		if (op == OP_CHOOSE)
			trying = *plmn;
		tell(op == OP_CHOOSE ? L23_NETWORK_TRYING : L23_NETWORK_SEARCHING, chosen(ms));
		return;
	}
	later = OP_NONE;
	if (!idle(ms)) {
		go(phase);
		tell(L23_NETWORK_BUSY, chosen(ms));
		return;
	}
	remember(ms);
	if (osmo_l23_gprs_leave_channel)
		osmo_l23_gprs_leave_channel(ms);
	manual_mode(ms);
	if (op == OP_SEARCH) {
		/* Also while a chosen network is tried: its place is among the found ones. */
		ms->plmn.state = GSM322_M3_NOT_ON_PLMN;
		forget_list(ms);
		send(ms, GSM322_EVENT_USER_RESEL, NULL);
		go(L23_NETWORK_SEARCHING);
	} else {
		trying = *plmn;
		send(ms, GSM322_EVENT_CHOOSE_PLMN, plmn);
		go(L23_NETWORK_TRYING);
	}
	tell(phase, before.manual);
}

void osmo_l23_network_update(void) {
	struct osmocom_ms *ms = first_ms();

	if (!ms || later || way_back.due || phase != L23_NETWORK_IDLE || !settled(ms))
		return;
	/* As the configuration has it, at the start */
	if (choice.manual != (ms->settings.plmn_mode == PLMN_MODE_MANUAL))
		tell(choice.state, !choice.manual);
	if (!choice.manual || ms->plmn.state != GSM322_M3_NOT_ON_PLMN || !ms->subscr.sim_valid ||
	    ms->cellsel.state == GSM322_PLMN_SEARCH ||
	    (ms->plmn.plmn.mcc && !refused(ms, &ms->plmn.plmn)))
		return;
	trying = ms->plmn.plmn;
	before.manual = false;
	back(ms, trying.mcc ? L23_NETWORK_REFUSED : L23_NETWORK_IDLE);
}

/* ---- any thread ---- */

static int ask(uint8_t op, const struct osmo_plmn_id *plmn) {
	if (wake_fd < 0)
		return -ENOTCONN;
	pthread_mutex_lock(&mutex);
	request.op = op;
	if (op == OP_SEARCH) /* at once, for a screen that opens with it */
		choice.state = L23_NETWORK_SEARCHING;
	if (plmn)
		request.plmn = *plmn;
	pthread_mutex_unlock(&mutex);
	return eventfd_write(wake_fd, 1) == 0 ? 0 : -EIO;
}

int osmo_l23_network_search(void) {
	return ask(OP_SEARCH, NULL);
}

int osmo_l23_network_choose(uint16_t mcc, uint16_t mnc, bool three_digits) {
	const struct osmo_plmn_id plmn = {.mcc = mcc, .mnc = mnc, .mnc_3_digits = three_digits};

	return mcc && mcc < 1000 && mnc < 1000 ? ask(OP_CHOOSE, &plmn) : -EINVAL;
}

int osmo_l23_network_automatic(void) {
	return ask(OP_AUTOMATIC, NULL);
}

int osmo_l23_network_cancel(void) {
	return ask(OP_CANCEL, NULL);
}

void osmo_l23_network_choice(struct l23_network_choice *out) {
	pthread_mutex_lock(&mutex);
	*out = choice;
	pthread_mutex_unlock(&mutex);
}

int osmo_l23_network_get(unsigned index, struct l23_network *out) {
	int ret = -ENOENT;

	pthread_mutex_lock(&mutex);
	if (index < choice.found) {
		*out = found[index];
		ret = 0;
	}
	pthread_mutex_unlock(&mutex);
	return ret;
}

void osmo_l23_network_callback(void (*changed)(void)) {
	changed_cb = changed;
}

static int wake_read(struct osmo_fd *ofd, unsigned int what) {
	eventfd_t count;
	struct osmo_plmn_id plmn;
	uint8_t op;

	(void)what;
	if (eventfd_read(ofd->fd, &count) != 0)
		return 0;
	pthread_mutex_lock(&mutex);
	op = request.op;
	plmn = request.plmn;
	request.op = OP_NONE;
	pthread_mutex_unlock(&mutex);
	if (op != OP_NONE)
		run(op, &plmn);
	return 0;
}

void osmo_l23_network_init(void) {
	int fd;

	osmo_timer_setup(&timer, tick, NULL);
	if (wake_fd >= 0 || (fd = eventfd(0, EFD_NONBLOCK)) < 0)
		return;
	osmo_fd_setup(&wake_oftd, fd, OSMO_FD_READ, wake_read, NULL, 0);
	if (osmo_fd_register(&wake_oftd) != 0) {
		close(fd);
		return;
	}
	wake_fd = fd;
}
