/* SPDX-License-Identifier: MIT */
/*
 * L1CTL between layer23 and layer 1 in one address space. It replaces layer23's
 * src/common/l1l2_interface.c (a Unix socket to the layer-1 process) with the same three
 * functions: layer2_open(), layer2_close(), osmo_send_l1().
 *
 * The GPRS stack starts with the transport in the "both" build.
 *
 * talloc isn't thread-safe, so layer 1 never allocates msgbs: osmo_l1ctl_inproc_rx() copies the
 * bytes into a ring under a mutex and signals an eventfd; layer23's osmo_select_main() loop reads
 * the eventfd, and the msgbs are allocated in its thread and passed to l1ctl_recv().
 */
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <l1ctl_proto.h>
#include <osmocom/bb/common/l1ctl.h>
#include <osmocom/bb/common/l1l2_interface.h>
#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/osmocom_data.h>
#include <osmocom/bb/common/sim.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/select.h>
#include <osmocom/core/signal.h>

#include "l23_bands.h"
#include "l23_files.h"
#include "l23_imeisv.h"
#include "l23_paging.h"
#include <siegsm/l23/osmo_l1ctl_inproc.h>
#include <siegsm/l23/osmo_mem.h>
#include <siegsm/l23/osmo_l23_call.h>
#include <siegsm/l23/osmo_l23_sms.h>
#include <siegsm/l23/osmo_l23_ussd.h>
#include <siegsm/l23/osmo_l23_sim.h>

#include "l23_network.h"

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

__attribute__((weak)) void osmo_l23_gprs_start(struct osmocom_ms *ms);

__attribute__((weak)) bool osmo_l23_gprs_full_ccch(const struct osmocom_ms *ms);

static osmo_probe_sink_t probe_sink;
extern void gsm322_idle_probe_result(struct osmocom_ms *, uint32_t, int) __attribute__((weak));
extern void gsm48_rr_handover_ind(struct osmocom_ms *, const struct osmo_l1ctl_handover_ind *) __attribute__((weak));
extern void gsm322_neighbour_id(struct osmocom_ms *, uint16_t, uint8_t) __attribute__((weak));

void osmo_l1ctl_inproc_set_probe_sink(osmo_probe_sink_t callback) {
	probe_sink = callback;
}

int osmo_l1ctl_idle_probe(uint16_t serving, uint16_t target, uint32_t token) {
	return probe_sink && gsm322_idle_probe_result ?
	       probe_sink(serving, target, token) : -ENOTSUP;
}

static osmo_l1ctl_handover_sink_t handover_sink;

void osmo_l1ctl_inproc_set_handover_sink(osmo_l1ctl_handover_sink_t callback) {
	handover_sink = callback;
}

int osmo_l1ctl_handover(const struct osmo_l1ctl_handover *req) {
	return handover_sink ? handover_sink(req) : -ENOTSUP;
}

static osmo_l1ctl_paging_sink_t paging_sink;
static struct l23_paging_cache paging;

void osmo_l1ctl_inproc_set_paging_sink(osmo_l1ctl_paging_sink_t callback) {
	paging_sink = callback;
}

static void update_paging(void) {
	if (!paging_sink)
		return;
	bool continuous = osmo_l23_gprs_full_ccch && osmo_l23_gprs_full_ccch(rx_ms);
	l23_publish_paging(&paging, l23_paging(rx_ms, continuous), paging_sink);
}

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

/* The next message's type, and the message dropped when it is a data block the stack can do
 * without while its memory is short: the cell repeats its broadcast blocks and RLC/MAC its
 * data. Confirmations stay; they wait in the ring when no msgb can be had. Under the lock. */
static bool ring_shed(void) {
	uint16_t n;
	uint8_t type;

	if (used < sizeof(n) + 1)
		return false;
	for (size_t i = 0; i < sizeof(n); i++)
		((uint8_t *)&n)[i] = ring[(tail + i) % RING_SIZE];
	type = ring[(tail + sizeof(n)) % RING_SIZE];
	if (type != L1CTL_DATA_IND && type != L1CTL_GPRS_DL_BLOCK_IND && type != L1CTL_TRAFFIC_IND)
		return false;
	tail = (tail + sizeof(n) + n) % RING_SIZE;
	used -= sizeof(n) + n;
	stats.shed++;
	return true;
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
		if (osmo_mem_shed()) {
			bool dropped;

			pthread_mutex_lock(&lock);
			dropped = ring_shed();
			pthread_mutex_unlock(&lock);
			if (dropped)
				continue;
		}
		struct msgb *msg = msgb_alloc_headroom(MSG_MAX + HEADROOM, HEADROOM, "l1ctl rx");
		uint16_t n;

		/* The message waits in the ring for the next wake-up. */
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
		/* LAPDm converts the RACH confirmation to RSL_MT_CHAN_CONF in this
		 * same msgb. Keep the owner with it even when earlier requests were
		 * refused, dropped during a cell search, or cancelled on assignment. */
		if (n >= sizeof(struct l1ctl_hdr) && msg->l1h[0] == L1CTL_RACH_CONF) {
			struct l1ctl_hdr *h = (struct l1ctl_hdr *)msg->l1h;

			msg->cb[INPROC_RACH_CB] = h->flags & INPROC_PACKET_RACH;
			h->flags &= ~INPROC_PACKET_RACH;
		}
		if (n == sizeof(struct l1ctl_hdr) + 1 && msg->l1h[0] == L1CTL_TRAFFIC_IND &&
		    msg->l1h[1] == INPROC_TCH_PERIOD) {
			uint8_t chan_nr = msg->l1h[sizeof(struct l1ctl_hdr)];
			msgb_free(msg);
			gsm48_rr_tch_period(rx_ms, chan_nr);
			continue;
		}
		if (n == sizeof(struct l1ctl_hdr) + sizeof(struct osmo_l1ctl_probe_result) &&
		    msg->l1h[0] == L1CTL_FBSB_CONF && msg->l1h[1] == INPROC_IDLE_NEIGHBOUR) {
			struct osmo_l1ctl_probe_result r;
			memcpy(&r, msg->l1h + sizeof(struct l1ctl_hdr), sizeof(r));
			msgb_free(msg);
			if (gsm322_idle_probe_result)
				gsm322_idle_probe_result(rx_ms, r.token, r.carrier);
			continue;
		}
		if (n == sizeof(struct l1ctl_hdr) + sizeof(struct osmo_l1ctl_handover_ind) &&
		    msg->l1h[0] == L1CTL_FBSB_CONF && msg->l1h[1] == INPROC_HANDOVER) {
			struct osmo_l1ctl_handover_ind ind;

			memcpy(&ind, msg->l1h + sizeof(struct l1ctl_hdr), sizeof(ind));
			msgb_free(msg);
			if (gsm48_rr_handover_ind)
				gsm48_rr_handover_ind(rx_ms, &ind);
			continue;
		}
		if (n == sizeof(struct l1ctl_hdr) + sizeof(struct osmo_l1ctl_neighbour_id) &&
		    msg->l1h[0] == L1CTL_FBSB_CONF && msg->l1h[1] == INPROC_NEIGHBOUR_ID) {
			struct osmo_l1ctl_neighbour_id id;

			memcpy(&id, msg->l1h + sizeof(struct l1ctl_hdr), sizeof(id));
			msgb_free(msg);
			if (gsm322_neighbour_id)
				gsm322_neighbour_id(rx_ms, id.arfcn, id.bsic);
			continue;
		}
		/* L1 ignores schedules queued while searching. Republish after
		 * camp resumes even if Layer 23 still selects the same cell. */
		if (n >= sizeof(struct l1ctl_hdr) && msg->l1h[0] == L1CTL_FBSB_CONF)
			paging.refresh = true;
		l1ctl_recv(rx_ms, msg);
	}
	/* The SIM reader's jobs go out from layer23's own thread (common/sim.c): the mobile app
	 * pumps them from its select loop, the modem app has no such pump, so the transport does. */
	gsm_sim_job_dequeue(rx_ms);
	update_paging();
	return 0;
}

static uint16_t bands = UINT16_MAX;
static char software_version[2] = {'0', '0'};

void osmo_l1ctl_inproc_set_bands(uint16_t mask) {
	bands = mask;
}

int osmo_l1ctl_inproc_set_software_version(unsigned major, unsigned minor) {
	if (major > 9 || minor > 9 || (major == 9 && minor == 9)) /* 99 is reserved */
		return -EINVAL;
	software_version[0] = (char)('0' + major);
	software_version[1] = (char)('0' + minor);
	return 0;
}

int layer2_open(struct osmocom_ms *ms, const char *socket_path) {
	int fd;

	(void)socket_path;
	if (rx_ms)
		return -EBUSY;
	l23_apply_bands(ms, bands);
	l23_apply_software_version(ms, software_version);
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
	paging = (struct l23_paging_cache){0};
	osmo_l23_sim_init();
	l23_files_init();
	osmo_l23_call_init();
	osmo_l23_network_init();
	osmo_l23_sms_init();
	osmo_l23_ussd_init();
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
	if (msg->len >= sizeof(struct l1ctl_hdr) &&
	    (msg->data[0] == L1CTL_FBSB_REQ || msg->data[0] == L1CTL_RESET_REQ))
		paging.refresh = true;
	/* A SIM command may carry a PIN or a PUK. */
	if (msg->len >= sizeof(struct l1ctl_hdr) && msg->data[0] != L1CTL_SIM_REQ)
		DEBUGP(DL1C, "Sending: '%s'\n", osmo_hexdump(msg->data, msg->len));
	if (sink) {
		stats.tx++;
		rc = sink(sink_data, msg->data, msg->len);
	} else {
		stats.tx_dropped++;
	}
	msgb_free(msg);
	return rc;
}

/* The socket protocol has no USFs. Keep the extension on the local
 * transport, in the same message as the slot mask and starting time. */
int osmo_l1ctl_inproc_ul_tbf(struct osmocom_ms *ms, uint8_t ref, uint8_t mask,
        uint32_t start_fn, const uint8_t usf[8]) {
	struct l1ctl_hdr *hdr;
	struct l1ctl_gprs_ul_tbf_cfg_req *req;
	struct osmo_l1ctl_usf *assigned;
	struct msgb *msg = msgb_alloc(sizeof(*hdr) + sizeof(*req) + sizeof(*assigned), "UL TBF");
	if (!msg)
		return -ENOMEM;
	hdr = (void *)msgb_put(msg, sizeof(*hdr));
	*hdr = (struct l1ctl_hdr){.msg_type = L1CTL_GPRS_UL_TBF_CFG_REQ};
	req = (void *)msgb_put(msg, sizeof(*req));
	*req = (struct l1ctl_gprs_ul_tbf_cfg_req){.tbf_ref = ref, .slotmask = mask,
	        .start_fn = htonl(start_fn)};
	assigned = (void *)msgb_put(msg, sizeof(*assigned));
	memcpy(assigned->slot, usf, sizeof(assigned->slot));
	return osmo_send_l1(ms, msg);
}

int osmo_l1ctl_inproc_pdch_param(struct osmocom_ms *ms, uint8_t ta, uint8_t tx_power) {
	struct l1ctl_hdr *hdr;
	struct l1ctl_info_ul *ul;
	struct l1ctl_par_req *req;
	struct msgb *msg = msgb_alloc(sizeof(*hdr) + sizeof(*ul) + sizeof(*req), "PDCH param");
	if (!msg)
		return -ENOMEM;
	hdr = (void *)msgb_put(msg, sizeof(*hdr));
	*hdr = (struct l1ctl_hdr){.msg_type = L1CTL_PARAM_REQ};
	ul = (void *)msgb_put(msg, sizeof(*ul));
	*ul = (struct l1ctl_info_ul){.chan_nr = RSL_CHAN_OSMO_PDCH};
	req = (void *)msgb_put(msg, sizeof(*req));
	*req = (struct l1ctl_par_req){.ta = (int8_t)ta, .tx_power = tx_power};
	return osmo_send_l1(ms, msg);
}

/* A parameter request that keeps the advance and the power, with more after it. */
static int packet_extra(struct osmocom_ms *ms, const void *extra, size_t len) {
	struct l1ctl_hdr *hdr;
	struct l1ctl_info_ul *ul;
	struct l1ctl_par_req *req;
	struct msgb *msg = msgb_alloc(sizeof(*hdr) + sizeof(*ul) + sizeof(*req) + len, "PDCH extra");
	if (!msg)
		return -ENOMEM;
	hdr = (void *)msgb_put(msg, sizeof(*hdr));
	*hdr = (struct l1ctl_hdr){.msg_type = L1CTL_PARAM_REQ};
	ul = (void *)msgb_put(msg, sizeof(*ul));
	*ul = (struct l1ctl_info_ul){.chan_nr = RSL_CHAN_OSMO_PDCH};
	req = (void *)msgb_put(msg, sizeof(*req));
	*req = (struct l1ctl_par_req){.ta = INPROC_TA_KEEP, .tx_power = INPROC_POWER_KEEP};
	memcpy(msgb_put(msg, len), extra, len);
	return osmo_send_l1(ms, msg);
}

int osmo_l1ctl_inproc_packet_power(struct osmocom_ms *ms, const struct osmo_l1ctl_packet_power *power) {
	return packet_extra(ms, power, sizeof(*power));
}

int osmo_l1ctl_inproc_packet_ptcch(struct osmocom_ms *ms, const struct osmo_l1ctl_packet_ptcch *ptcch) {
	return packet_extra(ms, ptcch, sizeof(*ptcch));
}

int osmo_l1ctl_inproc_packet_param_start(struct osmocom_ms *ms, uint32_t start_fn) {
	return packet_extra(ms, &start_fn, sizeof(start_fn));
}

int osmo_l1ctl_inproc_packet_assignment(struct osmocom_ms *ms, const struct osmo_l1ctl_packet_assignment *a) {
	return packet_extra(ms, a, sizeof(*a));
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
