/* SPDX-License-Identifier: MIT */
/* Send on layer23's event loop, reporting success on RP-ACK only. */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm411_sms.h>
#include <osmocom/bb/mobile/mncc.h>
#include <osmocom/bb/mobile/transaction.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/select.h>
#include <osmocom/core/timer.h>
#include <osmocom/gsm/protocol/gsm_04_11.h>
#include <siegsm/sms.h>
#include <siegsm/l23/osmo_l23_fdn.h>
#include <siegsm/l23/osmo_l23_sms.h>

#include "../../../../src/toolkit.h"
#include "l23_files.h"

#define REPEATS 2

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct osmo_fd wake;
static int wake_fd = -1;
static uint32_t pending;
static char address[sizeof(((struct gsm_sms *)0)->address)];
static struct siegsm_sms_data payload;
static struct gsm_sms *active;
static unsigned repeats; /* of the pending message so far */
static uint8_t rp_ref;   /* of the message in transfer */
static l23_sms_receive_fn receive_fn;
static l23_sms_result_fn result_fn;
static l23_sms_allowed_fn allowed_fn;
static struct osmo_timer_list release_timer;
static unsigned waits;

/* RP-SMMA. notice is the relay's handle on it while it waits for the answer. */
#define MEMORY_RETRY_S 30 /* TRAM, TS 24.011 section 10: 25 to 35 seconds */
static bool memory_due, memory_repeated;
static struct gsm_sms *notice;
static struct osmo_timer_list memory_timer;

void osmo_l23_sms_callbacks(l23_sms_receive_fn receive, l23_sms_result_fn result,
        l23_sms_allowed_fn allowed) {
	pthread_mutex_lock(&lock);
	receive_fn = receive;
	result_fn = result;
	allowed_fn = allowed;
	pthread_mutex_unlock(&lock);
}

int osmo_l23_sms_deliver(const uint8_t *sca, size_t sca_len, const uint8_t *tpdu, size_t bytes) {
	pthread_mutex_lock(&lock);
	l23_sms_receive_fn receive = receive_fn;
	pthread_mutex_unlock(&lock);
	int rc = receive ? receive(sca, sca_len, tpdu, bytes) : -ENODEV;
	/* EL71 A0E2F1AC, A0D9F69A: after "memory exceeded" the network holds everything back. */
	return rc == -ENOSPC ? GSM411_RP_CAUSE_MT_MEM_EXCEEDED : rc ? GSM411_RP_CAUSE_PROTOCOL_ERR : 0;
}

/* ---- messages for the card itself (EL71 A0D9F1A4, A09BBFB4) ---- */

#define REPORT_TEXT 160

/* The message that the card has: layer23's thread, but for the answer, which lock guards. */
static struct {
	struct gsm_trans *trans;
	uint8_t ref, pid, dcs;
	bool answered;
	uint8_t sw1, n, data[REPORT_TEXT];
} download;

/* TS 23.040 9.2.3.9 and 9.2.3.10: a data download with class 2. */
static bool for_card(const uint8_t *tpdu, size_t bytes) {
	if (bytes < 2 || (tpdu[0] & 3))
		return false;
	size_t at = 3u + (tpdu[1] + 1u) / 2;
	if (tpdu[1] > 20 || bytes < at + 10 || (tpdu[at] != 0x7f && tpdu[at] != 0x7c))
		return false;
	uint8_t dcs = tpdu[at + 1], group = dcs >> 4;
	return (dcs & 3) == 2 && (group == 15 || (group < 8 && (group & 1)));
}

/* The network's side may have ended while the card worked. */
static bool waits_for_answer(const struct gsm_trans *trans) {
	const struct osmocom_ms *ms;
	const struct gsm_trans *t;

	llist_for_each_entry(ms, &ms_list, entity)
		llist_for_each_entry(t, &ms->trans_list, entry)
			if (t == trans)
				return t->protocol == GSM48_PDISC_SMS &&
				       t->sms.smr_inst.rp_state == GSM411_RPS_WAIT_TO_TX_RP_ACK;
	return false;
}

bool osmo_l23_sms_download(struct gsm_trans *trans, uint8_t ref, const uint8_t *sca, size_t sca_len,
        const uint8_t *tpdu, size_t bytes) {
	int rc = -EBUSY;

	if (!l23_sim_service(26) || !for_card(tpdu, bytes))
		return false;
	pthread_mutex_lock(&lock);
	bool busy = download.trans && download.trans != trans && waits_for_answer(download.trans);
	if (!busy) {
		size_t at = 3u + (tpdu[1] + 1u) / 2;
		download.trans = trans;
		download.ref = ref;
		download.pid = tpdu[at];
		download.dcs = tpdu[at + 1];
		download.answered = false;
	}
	pthread_mutex_unlock(&lock);
	if (!busy) {
		rc = toolkit_download(sca, sca_len, tpdu, bytes);
		if (!rc)
			return true;
		download.trans = NULL;
	}
	if (rc == -ENOTSUP)
		return false;
	/* The card is still at the last one, no memory, or too long for it. */
	osmo_l23_sms_answer(trans, ref, rc == -EBUSY ? GSM411_RP_CAUSE_PROTOCOL_ERR :
	        rc == -ENOMEM ? GSM411_RP_CAUSE_MT_MEM_EXCEEDED : GSM411_RP_CAUSE_SEMANT_INC_MSG, NULL, 0);
	return true;
}

void osmo_l23_sms_downloaded(uint8_t sw1, const uint8_t *data, size_t n) {
	pthread_mutex_lock(&lock);
	download.sw1 = sw1;
	download.n = (uint8_t)(n < REPORT_TEXT ? n : REPORT_TEXT);
	memcpy(download.data, data, download.n);
	download.answered = true;
	if (wake_fd >= 0)
		(void)eventfd_write(wake_fd, 1);
	pthread_mutex_unlock(&lock);
}

/* SMS-DELIVER-REPORT, TS 23.040 9.2.2.1a. */
static void download_answer(void) {
	uint8_t report[6 + REPORT_TEXT], at = 1, cause = 0;

	pthread_mutex_lock(&lock);
	bool due = download.answered && download.trans;
	struct gsm_trans *trans = download.trans;
	uint8_t sw1 = download.sw1, n = download.n;
	if (due) {
		download.answered = false;
		download.trans = NULL;
	}
	report[0] = 0;
	if (sw1 == 0x9e || sw1 == 0x93) {
		cause = GSM411_RP_CAUSE_PROTOCOL_ERR;
		report[at++] = sw1 == 0x93 ? 0xd4 : 0xd5;
	} else if (sw1 != 0x90 && sw1 != 0x91 && sw1 != 0x9f) {
		cause = GSM411_RP_CAUSE_SEMANT_INC_MSG;
	}
	report[at++] = 0;
	if (n && (sw1 == 0x9e || sw1 == 0x9f)) {
		report[at - 1] = 7; /* PID, DCS and user data follow */
		report[at++] = download.pid;
		report[at++] = download.dcs;
		report[at++] = siegsm_sms_coding(download.dcs) == SIEGSM_SMS_GSM7 ? (uint8_t)(n * 8 / 7) : n;
		memcpy(report + at, download.data, n);
		at = (uint8_t)(at + n);
	}
	pthread_mutex_unlock(&lock);
	if (due && waits_for_answer(trans))
		osmo_l23_sms_answer(trans, download.ref, cause, report,
		        sw1 == 0x9e || sw1 == 0x93 || at > 2 ? at : 0);
}

static void finish(int result) {
	pthread_mutex_lock(&lock);
	uint32_t id = pending;
	pending = 0;
	active = NULL;
	l23_sms_result_fn done = result_fn;
	if (memory_due)
		(void)eventfd_write(wake_fd, 1);
	pthread_mutex_unlock(&lock);
	if (id && done)
		done(id, result);
}

static void memory_done(int result) {
	pthread_mutex_lock(&lock);
	notice = NULL;
	memory_due = false;
	if (result && !memory_repeated) {
		memory_repeated = true;
		osmo_timer_schedule(&memory_timer, MEMORY_RETRY_S, 0);
	}
	if (pending)
		(void)eventfd_write(wake_fd, 1);
	pthread_mutex_unlock(&lock);
}

/* The causes after which the stock gives up (EL71 A0E2ED96): the number, the subscription or the
 * message is wrong, and stays so. */
static bool final(uint8_t cause) {
	static const uint8_t causes[] = {1, 8, 10, 21, 28, 30, 95, 96, 97, 99};
	return memchr(causes, cause, sizeof(causes)) != NULL;
}

bool osmo_l23_sms_repeated(const struct gsm_sms *sms) {
	return sms == active && repeats;
}

uint8_t osmo_l23_sms_rp_ref(const struct gsm_sms *sms) {
	return sms == active || sms == notice ? rp_ref : sms->msg_ref;
}

bool osmo_l23_sms_more(const struct gsm_sms *sms) {
	return sms == active && payload.udhi && payload.data[6] < payload.data[5];
}

bool osmo_l23_sms_duplicate(const struct gsm_sms *sms, uint8_t fcs) {
	return osmo_l23_sms_repeated(sms) && fcs == 0xc5;
}

static void repeat(void) {
	pthread_mutex_lock(&lock);
	active = NULL;
	repeats++;
	(void)eventfd_write(wake_fd, 1);
	pthread_mutex_unlock(&lock);
}

void osmo_l23_sms_report(struct gsm_sms *sms, uint8_t cause) {
	if (sms && sms == active && cause && !final(cause) && repeats < REPEATS)
		repeat();
	else if (sms && sms == active)
		finish(cause);
	else if (sms && sms == notice)
		memory_done(cause);
}

static void failed(int result) {
	if (pending)
		finish(result);
	else
		memory_done(result);
}

static void dispatch(void *unused) {
	(void)unused;
	pthread_mutex_lock(&lock);
	l23_sms_allowed_fn allowed = allowed_fn;
	bool idle = !active && !notice && (pending || memory_due);
	pthread_mutex_unlock(&lock);
	if (!idle)
		return;
	if (!allowed || !allowed()) {
		failed(-EPERM);
		return;
	}
	if (llist_empty(&ms_list)) {
		failed(-ENOTCONN);
		return;
	}
	struct osmocom_ms *ms = llist_first_entry(&ms_list, struct osmocom_ms, entity);
	/* Layer23 rejects MMSMS_EST_REQ during WAIT_NETWORK_CMD. Allow
	 * T3240 (10 seconds) to finish. */
	if (ms->mmlayer.state == GSM48_MM_ST_WAIT_NETWORK_CMD) {
		if (++waits > 120)
			failed(-ETIMEDOUT);
		else
			osmo_timer_schedule(&release_timer, 0, 100000);
		return;
	}
	if (!pending) {
		struct gsm_sms *sms = sms_alloc();
		if (!sms) {
			memory_done(-ENOMEM);
			return;
		}
		sms->msg_ref = ++rp_ref;
		notice = sms;
		if (gsm411_tx_sms_submit(ms, NULL, sms) < 0 && notice)
			memory_done(-EIO);
		return;
	}
	const char *sca = ms->subscr.sms_sca[0] ? ms->subscr.sms_sca : ms->settings.sms_sca;
	if (!sca[0]) {
		finish(-EDESTADDRREQ);
		return;
	}
	struct gsm_sms *sms = sms_alloc();
	if (!sms) {
		finish(-ENOMEM);
		return;
	}
	pthread_mutex_lock(&lock);
	memcpy(sms->address, address, sizeof(address));
	sms->msg_ref = payload.reference;
	sms->validity_minutes = payload.validity;
	sms->status_rep_req = payload.request_report;
	sms->ud_hdr_ind = payload.udhi;
	sms->data_coding_scheme = payload.dcs;
	sms->user_data_len = payload.udl;
	memcpy(sms->user_data, payload.data, sizeof(payload.data));
	active = sms;
	rp_ref++;
	pthread_mutex_unlock(&lock);
	if (!repeats)
		l23_sms_reference_used(payload.reference);
	int rc = gsm411_tx_sms_submit(ms, sca, sms);
	if (rc < 0 && active)
		finish(rc);
}

static int submit(struct osmo_fd *ofd, unsigned what) {
	eventfd_t count;
	(void)what;
	if (eventfd_read(ofd->fd, &count) == 0) {
		waits = 0;
		download_answer();
		dispatch(NULL);
	}
	return 0;
}

static void memory_retry(void *unused) {
	(void)unused;
	pthread_mutex_lock(&lock);
	memory_due = true;
	(void)eventfd_write(wake_fd, 1);
	pthread_mutex_unlock(&lock);
}

int osmo_l23_sms_memory_available(void) {
	int ret = 0;
	pthread_mutex_lock(&lock);
	if (wake_fd < 0) {
		ret = -ENOTCONN;
	} else if (!memory_due) {
		memory_due = true;
		memory_repeated = false;
		if (eventfd_write(wake_fd, 1) != 0) {
			ret = -errno;
			memory_due = false;
		}
	}
	pthread_mutex_unlock(&lock);
	return ret;
}

void osmo_l23_sms_init(void) {
	pthread_mutex_lock(&lock);
	if (wake_fd < 0) {
		int fd = eventfd(0, EFD_NONBLOCK);
		if (fd >= 0) {
			osmo_timer_setup(&release_timer, dispatch, NULL);
			osmo_timer_setup(&memory_timer, memory_retry, NULL);
			osmo_fd_setup(&wake, fd, OSMO_FD_READ, submit, NULL, 0);
			if (osmo_fd_register(&wake) == 0)
				wake_fd = fd;
			else
				close(fd);
		}
	}
	pthread_mutex_unlock(&lock);
}

int osmo_l23_sms_send(uint32_t id, const char *number, const struct siegsm_sms_data *data) {
	if (!id || !number || !*number || strlen(number) >= sizeof(address) || !data ||
	        !data->udl || (data->dcs == 0 ? data->udl > 160 :
	        (data->dcs != 8 || data->udl > 140 || data->udl % 2 != data->udhi)) ||
	        (data->udhi && (data->udl <= 7 || data->data[0] != 6 || data->data[1] != 8 ||
	        data->data[2] != 4 || !data->data[6] || data->data[6] > data->data[5])))
		return -EINVAL;
	int ret = osmo_l23_fdn_check(number);
	if (ret)
		return ret;
	pthread_mutex_lock(&lock);
	if (wake_fd < 0 || !result_fn) {
		ret = -ENOTCONN;
	} else if (pending) {
		ret = -EBUSY;
	} else {
		pending = id;
		repeats = 0;
		strcpy(address, number);
		payload = *data;
		if (eventfd_write(wake_fd, 1) != 0) {
			ret = -errno;
			pending = 0;
		}
	}
	pthread_mutex_unlock(&lock);
	return ret;
}
