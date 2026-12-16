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
#include <osmocom/core/linuxlist.h>
#include <osmocom/core/select.h>
#include <osmocom/gsm/protocol/gsm_04_11.h>
#include <siegsm/sms.h>
#include "osmo_l23_sms.h"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct osmo_fd wake;
static int wake_fd = -1;
static uint32_t pending;
static char address[sizeof(((struct gsm_sms *)0)->address)];
static struct siegsm_sms_data payload;
static struct gsm_sms *active;
static l23_sms_receive_fn receive_fn;
static l23_sms_result_fn result_fn;

void osmo_l23_sms_callbacks(l23_sms_receive_fn receive, l23_sms_result_fn result) {
	pthread_mutex_lock(&lock);
	receive_fn = receive;
	result_fn = result;
	pthread_mutex_unlock(&lock);
}

int osmo_l23_sms_deliver(const uint8_t *sca, size_t sca_len, const uint8_t *tpdu, size_t bytes) {
	pthread_mutex_lock(&lock);
	l23_sms_receive_fn receive = receive_fn;
	pthread_mutex_unlock(&lock);
	if (!receive)
		return GSM411_RP_CAUSE_MT_MEM_EXCEEDED;
	int rc = receive(sca, sca_len, tpdu, bytes);
	if (rc == -ENOTSUP || rc == -EILSEQ || rc == -EINVAL)
		return GSM411_RP_CAUSE_SEMANT_INC_MSG;
	return rc ? GSM411_RP_CAUSE_MT_MEM_EXCEEDED : 0;
}

static void finish(int result) {
	pthread_mutex_lock(&lock);
	uint32_t id = pending;
	pending = 0;
	active = NULL;
	l23_sms_result_fn done = result_fn;
	pthread_mutex_unlock(&lock);
	if (id && done)
		done(id, result);
}

void osmo_l23_sms_report(struct gsm_sms *sms, uint8_t cause) {
	if (sms == active)
		finish(cause);
}

static int submit(struct osmo_fd *ofd, unsigned what) {
	eventfd_t count;
	(void)what;
	if (eventfd_read(ofd->fd, &count) != 0)
		return 0;
	if (llist_empty(&ms_list)) {
		finish(-ENOTCONN);
		return 0;
	}
	struct osmocom_ms *ms = llist_first_entry(&ms_list, struct osmocom_ms, entity);
	const char *sca = ms->subscr.sms_sca[0] ? ms->subscr.sms_sca : ms->settings.sms_sca;
	if (!sca[0]) {
		finish(-EDESTADDRREQ);
		return 0;
	}
	struct gsm_sms *sms = sms_alloc();
	if (!sms) {
		finish(-ENOMEM);
		return 0;
	}
	pthread_mutex_lock(&lock);
	memcpy(sms->address, address, sizeof(address));
	sms->msg_ref = (uint8_t)(pending + (payload.udhi ? payload.data[6] - 1 : 0));
	sms->ud_hdr_ind = payload.udhi;
	sms->data_coding_scheme = payload.dcs;
	sms->user_data_len = payload.udl;
	memcpy(sms->user_data, payload.data, sizeof(payload.data));
	active = sms;
	pthread_mutex_unlock(&lock);
	int rc = gsm411_tx_sms_submit(ms, sca, sms);
	if (rc < 0 && active)
		finish(rc);
	return 0;
}

void osmo_l23_sms_init(void) {
	pthread_mutex_lock(&lock);
	if (wake_fd < 0) {
		int fd = eventfd(0, EFD_NONBLOCK);
		if (fd >= 0) {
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
	int ret = 0;
	pthread_mutex_lock(&lock);
	if (wake_fd < 0 || !result_fn) {
		ret = -ENOTCONN;
	} else if (pending) {
		ret = -EBUSY;
	} else {
		pending = id;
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
