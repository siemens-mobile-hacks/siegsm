/* SPDX-License-Identifier: MIT */
/*
 * The access point that the user chose (include/siegsm/l23/osmo_l23_apn.h). Its name replaces the one
 * of the configuration, and the protocol options of the activation (3GPP TS 24.008 10.5.6.3) get what
 * the stock sends: the user and the password as a PAP request, and the question for the name servers as
 * IPCP's options 129 and 131, without which a network need not tell any.
 */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/core/select.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>
#include <osmocom/gprs/sm/sm_private.h>

#include <siegsm/l23/osmo_l23_apn.h>

#include "l23_apn.h"
#include "l23_gprs_retry.h"

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static struct l23_apn chosen; /* no name: the configuration's */
static char *configured;      /* the configuration's name, once replaced */
static int wake_fd = -1;
static struct osmo_fd wake_oftd;

static bool valid(const struct l23_apn *a) {
	static const char letters[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-";
	const char *p = a->name;

	if (!memchr(a->name, 0, sizeof(a->name)) || !memchr(a->user, 0, sizeof(a->user)) ||
	    !memchr(a->password, 0, sizeof(a->password)))
		return false;
	for (;; p++) {
		size_t n = strspn(p, letters);

		if (n == 0 || n > 63)
			return false;
		p += n;
		if (*p != '.')
			return *p == '\0';
	}
}

int osmo_l23_apn_set(const struct l23_apn *apn) {
	if (apn && !valid(apn))
		return -EINVAL;
	pthread_mutex_lock(&mutex);
	if (apn)
		chosen = *apn;
	else
		memset(&chosen, 0, sizeof(chosen));
	pthread_mutex_unlock(&mutex);
	if (wake_fd >= 0)
		(void)eventfd_write(wake_fd, 1);
	return 0;
}

static uint8_t options(const struct l23_apn *a, uint8_t *out) {
	static const uint8_t ipcp[] = {
	        0x80, 0x21, 16, 1, 1, 0, 16, 129, 6, 0, 0, 0, 0, 131, 6, 0, 0, 0, 0};
	uint8_t n = 0;

	out[n++] = 0x80; /* PPP */
	if (a->user[0]) {
		uint8_t user = (uint8_t)strlen(a->user), password = (uint8_t)strlen(a->password);
		uint8_t len = (uint8_t)(user + password + 6);
		const uint8_t head[] = {0xc0, 0x23, len, 1, 1, 0, len, user};

		memcpy(out + n, head, sizeof(head));
		n += sizeof(head);
		memcpy(out + n, a->user, user);
		n += user;
		out[n++] = password;
		memcpy(out + n, a->password, password);
		n += password;
	}
	memcpy(out + n, ipcp, sizeof(ipcp));
	return n + sizeof(ipcp);
}

void osmo_l23_apn_apply(struct osmobb_apn *apn) {
	osmo_static_assert(sizeof(apn->pdp.pco) >= 1 + 8 + 1 + 2 * L23_APN_SECRET + 19, room);
	const char *name;

	pthread_mutex_lock(&mutex);
	if (!configured)
		configured = talloc_strdup(apn, apn->cfg.name);
	name = chosen.name[0] ? chosen.name : configured;
	if (name && strcmp(apn->cfg.name, name)) {
		char *copy = talloc_strdup(apn, name);

		if (copy) {
			talloc_free(apn->cfg.name);
			apn->cfg.name = copy;
		}
	}
	apn->pdp.pco_len = options(&chosen, apn->pdp.pco);
	pthread_mutex_unlock(&mutex);
}

static bool each_context(bool (*fn)(struct gprs_sm_entity *sme)) {
	struct gprs_sm_ms *ms;
	bool any = false;

	if (!g_sm_ctx)
		return false;
	llist_for_each_entry(ms, &g_sm_ctx->ms_list, list) {
		for (unsigned i = 0; i < ARRAY_SIZE(ms->pdp); i++)
			any |= ms->pdp[i] && fn(ms->pdp[i]);
	}
	return any;
}

static bool end(struct gprs_sm_entity *sme) {
	enum gsm48_gsm_cause cause = GSM_CAUSE_DEACT_REGULAR;
	uint32_t state = sme->ms_fsm.fi->state;

	if (state != GPRS_SM_MS_ST_PDP_ACTIVE && state != GPRS_SM_MS_ST_PDP_ACTIVE_PENDING)
		return false;
	osmo_fsm_inst_dispatch(sme->ms_fsm.fi, GPRS_SM_MS_EV_TX_DEACT_PDP_CTX_REQ, &cause);
	return true;
}

static bool ending(struct gprs_sm_entity *sme) {
	return sme->ms_fsm.fi->state == GPRS_SM_MS_ST_PDP_INACTIVE_PENDING;
}

void osmo_l23_apn_end_contexts(void) {
	(void)each_context(end);
}

bool osmo_l23_apn_ending(void) {
	return each_context(ending);
}

static int wake_read(struct osmo_fd *ofd, unsigned int what) {
	eventfd_t count;
	struct osmocom_ms *ms;

	(void)what;
	(void)eventfd_read(ofd->fd, &count);
	llist_for_each_entry(ms, &ms_list, entity) {
		LOGP(DSM, LOGL_NOTICE, "The access point changed\n");
		osmo_l23_gprs_apn_changed(ms);
		break;
	}
	return 0;
}

void osmo_l23_apn_init(void) {
	int fd;

	if (wake_fd >= 0 || (fd = eventfd(0, EFD_NONBLOCK)) < 0)
		return;
	osmo_fd_setup(&wake_oftd, fd, OSMO_FD_READ, wake_read, NULL, 0);
	if (osmo_fd_register(&wake_oftd) != 0) {
		close(fd);
		return;
	}
	wake_fd = fd;
}
