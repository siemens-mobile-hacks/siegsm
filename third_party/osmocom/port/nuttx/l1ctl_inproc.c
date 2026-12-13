/* SPDX-License-Identifier: MIT */
/*
 * L1CTL between layer23 and layer 1 in one address space (S8.3). It replaces layer23's
 * src/common/l1l2_interface.c (a Unix socket to the layer-1 process) with the same three
 * functions: layer2_open(), layer2_close(), osmo_send_l1().
 *
 * The "both" build hangs two hooks on it (l23_gprs.c): the GPRS stack starts with the transport,
 * and sees every message layer23 sends.
 *
 * talloc isn't thread-safe, so layer 1 never allocates msgbs: osmo_l1ctl_inproc_rx() copies the
 * bytes into a ring under a mutex and signals an eventfd; layer23's osmo_select_main() loop reads
 * the eventfd, and the msgbs are allocated in its thread and passed to l1ctl_recv().
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <osmocom/bb/common/l1ctl.h>
#include <osmocom/bb/common/l1l2_interface.h>
#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/sim.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/select.h>
#include <osmocom/core/signal.h>

#include "osmo_l1ctl_inproc.h"
#include "osmo_l23_call.h"
#include "osmo_l23_sms.h"
#include "osmo_l23_sim.h"

#define RING_SIZE 4096
#define MSG_MAX 256
#define HEADROOM 32

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t ring[RING_SIZE];
static size_t head, tail, used;
static struct osmo_fd efd = {.fd = -1};
static struct osmocom_ms *rx_ms;
static osmo_l1ctl_sink_t sink;
static void *sink_data;
static struct osmo_l1ctl_inproc_stats stats;
static bool loss_pending;

/* Weak: only the "both" build has more than layer23's own user of the layer (the mobile RR and
 * the packet FSM, port/nuttx/l23_gprs.c), which must tell their channel requests apart. Called
 * in layer23's thread for every message before it goes to the sink. */
__attribute__((weak)) void osmo_l23_gprs_start(struct osmocom_ms *ms);
__attribute__((weak)) void osmo_l23_l1ctl_tx_hook(struct osmocom_ms *ms, const struct msgb *msg);
__attribute__((weak)) void osmo_l23_rach_dropped(struct osmocom_ms *ms);

/* The ring's own message for osmo_l1ctl_inproc_rach_dropped(): an L1CTL header (msg_type, flags,
 * two padding octets) with a type L1CTL does not use, taken out before l1ctl_recv(). */
#define RACH_DROPPED 0xF0u

static void ring_put(const uint8_t *p, size_t n) {
	for (size_t i = 0; i < n; i++) {
		ring[head] = p[i];
		head = (head + 1) % RING_SIZE;
	}
	used += n;
}

static void ring_get(uint8_t *p, size_t n) {
	for (size_t i = 0; i < n; i++) {
		p[i] = ring[tail];
		tail = (tail + 1) % RING_SIZE;
	}
	used -= n;
}

int osmo_l1ctl_inproc_rx(const uint8_t *msg, size_t len) {
	uint16_t n = (uint16_t)len;
	int fd;

	if (len == 0 || len > MSG_MAX)
		return -EINVAL;
	pthread_mutex_lock(&lock);
	fd = efd.fd;
	if (fd < 0) {
		pthread_mutex_unlock(&lock);
		return -ENOTCONN;
	}
	if (RING_SIZE - used < sizeof(n) + len) {
		stats.rx_dropped++;
		pthread_mutex_unlock(&lock);
		return -EAGAIN;
	}
	ring_put((const uint8_t *)&n, sizeof(n));
	ring_put(msg, len);
	pthread_mutex_unlock(&lock);
	eventfd_write(fd, 1);
	return 0;
}

int osmo_l1ctl_inproc_rach_dropped(void) {
	static const uint8_t h[4] = {RACH_DROPPED};

	return osmo_l1ctl_inproc_rx(h, sizeof(h));
}

int osmo_l1ctl_inproc_loss(void) {
	int fd;

	pthread_mutex_lock(&lock);
	fd = efd.fd;
	if (fd >= 0)
		loss_pending = true;
	pthread_mutex_unlock(&lock);
	if (fd < 0)
		return -ENOTCONN;
	eventfd_write(fd, 1);
	return 0;
}

static int efd_cb(struct osmo_fd *ofd, unsigned int what) {
	eventfd_t count;
	bool loss;

	(void)what;
	eventfd_read(ofd->fd, &count);
	pthread_mutex_lock(&lock);
	loss = loss_pending;
	loss_pending = false;
	pthread_mutex_unlock(&lock);
	/* What layer23's l1ctl.c raises itself when the paging blocks stop decoding. */
	if (loss)
		osmo_signal_dispatch(SS_L1CTL, S_L1CTL_LOSS_IND, rx_ms);
	for (;;) {
		struct msgb *msg = msgb_alloc_headroom(MSG_MAX + HEADROOM, HEADROOM, "l1ctl rx");
		uint16_t n;

		if (!msg)
			break;
		pthread_mutex_lock(&lock);
		if (used < sizeof(n)) {
			pthread_mutex_unlock(&lock);
			msgb_free(msg);
			break;
		}
		ring_get((uint8_t *)&n, sizeof(n));
		msg->l1h = msgb_put(msg, n);
		ring_get(msg->l1h, n);
		stats.rx++;
		pthread_mutex_unlock(&lock);
		if (n >= 1 && msg->l1h[0] == RACH_DROPPED) {
			if (osmo_l23_rach_dropped)
				osmo_l23_rach_dropped(rx_ms);
			msgb_free(msg);
			continue;
		}
		l1ctl_recv(rx_ms, msg);
	}
	/* The SIM reader's jobs go out from layer23's own thread (common/sim.c): the mobile app
	 * pumps them from its select loop, the modem app has no such pump, so the transport does. */
	gsm_sim_job_dequeue(rx_ms);
	return 0;
}

int layer2_open(struct osmocom_ms *ms, const char *socket_path) {
	int fd;

	(void)socket_path;
	if (rx_ms)
		return -EBUSY;
	if (osmo_l23_gprs_start)
		osmo_l23_gprs_start(ms);
	fd = eventfd(0, EFD_NONBLOCK);
	if (fd < 0)
		return -errno;
	osmo_fd_setup(&efd, fd, OSMO_FD_READ, efd_cb, NULL, 0);
	if (osmo_fd_register(&efd) < 0) {
		close(fd);
		efd.fd = -1;
		return -EIO;
	}
	rx_ms = ms;
	osmo_l23_sim_init();
	osmo_l23_call_init();
	osmo_l23_sms_init();
	return 0;
}

int layer2_close(struct osmocom_ms *ms) {
	if (!rx_ms || ms != rx_ms)
		return -EINVAL;
	osmo_fd_unregister(&efd);
	pthread_mutex_lock(&lock);
	close(efd.fd);
	efd.fd = -1;
	head = tail = used = 0;
	pthread_mutex_unlock(&lock);
	rx_ms = NULL;
	return 0;
}

int osmo_send_l1(struct osmocom_ms *ms, struct msgb *msg) {
	int rc = 0;

	(void)ms;
	DEBUGP(DL1C, "Sending: '%s'\n", osmo_hexdump(msg->data, msg->len));
	if (osmo_l23_l1ctl_tx_hook)
		osmo_l23_l1ctl_tx_hook(ms, msg);
	if (sink) {
		stats.tx++;
		rc = sink(sink_data, msg->data, msg->len);
	} else {
		stats.tx_dropped++;
	}
	msgb_free(msg);
	return rc;
}

void osmo_l1ctl_inproc_set_sink(osmo_l1ctl_sink_t s, void *data) {
	sink = s;
	sink_data = data;
}

void osmo_l1ctl_inproc_stats(struct osmo_l1ctl_inproc_stats *out) {
	pthread_mutex_lock(&lock);
	*out = stats;
	pthread_mutex_unlock(&lock);
}
