/* SPDX-License-Identifier: MIT */
/*
 * The packet service's two SIM files (GSM 11.11 10.3.33, 10.3.34). subscriber.c reads EF-LOCIGPRS into
 * ms->subscr.gprs and can write it, but nothing did. EF-KcGPRS is the packet service's own key: the
 * circuit-switched one of EF-Kc is another one, so GMM's authentication does not go through
 * gsm_subscr_generate_kc(), which stores its result there.
 *
 * A file that could not be read is not written: SIMs without the packet service have neither.
 */
#include <errno.h>
#include <string.h>

#include <osmocom/bb/common/logging.h>
#include <osmocom/bb/common/sim.h>
#include <osmocom/bb/common/subscriber.h>
#include <osmocom/bb/modem/gmm.h>
#include <osmocom/core/msgb.h>
#include <osmocom/gsm/gsm48.h>

#include "l23_files.h"
#include "l23_gprs_sim.h"

#define EF_KCGPRS     0x6f52
#define KC_LEN        8
#define KCGPRS_LEN    9
#define CKSN_NONE     7
#define LAC_DELETED   0xfffe /* GSM 11.11 10.3.33 */
#define RAC_DELETED   0xff

static struct {
	bool loci;            /* EF-LOCIGPRS was read */
	bool kc;              /* EF-KcGPRS was read */
	uint8_t key[KCGPRS_LEN]; /* as in the file: Kc and its sequence number */
	uint8_t auth_seq;
	struct {
		uint32_t ptmsi, ptmsi_sig;
		struct gprs_ra_id rai;
		uint8_t gu_state;
	} stored;
} s = {.key[KC_LEN] = CKSN_NONE};

static bool reader(const struct osmocom_ms *ms) {
	return ms->subscr.sim_valid && GSM_SIM_IS_READER(ms->subscr.sim_type);
}

static int job(struct osmocom_ms *ms, uint8_t type, uint16_t file,
               void (*answer)(struct osmocom_ms *, struct msgb *), const uint8_t *data, size_t n) {
	uint32_t handle = sim_open(ms, answer);
	struct msgb *msg = handle ? gsm_sim_msgb_alloc(handle, type) : NULL;
	struct sim_hdr *sh;

	if (!msg) {
		if (handle)
			sim_close(ms, handle);
		return -ENOMEM;
	}
	sh = (struct sim_hdr *)msg->data;
	sh->path[0] = DF_GSM;
	sh->path[1] = 0;
	sh->file = file;
	if (n)
		memcpy(msgb_put(msg, n), data, n);
	sim_job(ms, msg);
	return 0;
}

/* The answer's data, or NULL after an error or a shorter answer. */
static const uint8_t *answered(const struct msgb *msg, size_t n) {
	const struct sim_hdr *sh = (const struct sim_hdr *)msg->data;

	return sh->job_type != SIM_JOB_ERROR && msg->len >= sizeof(*sh) + n ? msg->data + sizeof(*sh) : NULL;
}

static void done(struct osmocom_ms *ms, struct msgb *msg) {
	sim_close(ms, ((const struct sim_hdr *)msg->data)->handle);
	msgb_free(msg);
}

static void on_key(struct osmocom_ms *ms, struct msgb *msg) {
	const uint8_t *data = answered(msg, KCGPRS_LEN);

	if (data) {
		s.kc = true;
		/* an authentication may have been quicker */
		if ((s.key[KC_LEN] & 7) == CKSN_NONE)
			memcpy(s.key, data, KCGPRS_LEN);
	}
	done(ms, msg);
}

void osmo_l23_gprs_sim_attached(struct osmocom_ms *ms) {
	struct gsm_subscriber *subscr = &ms->subscr;

	memset(&s, 0, sizeof(s));
	s.key[KC_LEN] = CKSN_NONE;
	if (!reader(ms))
		return;
	s.loci = subscr->gprs.rai_valid;
	if (!s.loci) {
		subscr->gprs.ptmsi = subscr->gprs.ptmsi_sig = GSM_RESERVED_TMSI;
		subscr->gprs.gu_state = GSM_SIM_GU2_NOT_UPDATED;
	}
	s.stored.ptmsi = subscr->gprs.ptmsi;
	s.stored.ptmsi_sig = subscr->gprs.ptmsi_sig;
	s.stored.rai = subscr->gprs.rai;
	s.stored.gu_state = subscr->gprs.gu_state;
	if (subscr->gprs.rai.lac == 0) {
		subscr->gprs.rai.lac = LAC_DELETED;
		subscr->gprs.rai.rac = RAC_DELETED;
	}
	(void)job(ms, SIM_JOB_READ_BINARY, EF_KCGPRS, on_key, NULL, 0);
}

void osmo_l23_gprs_sim_store(struct osmocom_ms *ms) {
	const struct gsm_subscriber *subscr = &ms->subscr;

	if (!s.loci || !reader(ms) ||
	    (s.stored.ptmsi == subscr->gprs.ptmsi && s.stored.ptmsi_sig == subscr->gprs.ptmsi_sig &&
	     s.stored.gu_state == subscr->gprs.gu_state &&
	     gsm48_ra_equal(&s.stored.rai, &subscr->gprs.rai)))
		return;
	if (gsm_subscr_write_locigprs(ms) < 0)
		return;
	s.stored.ptmsi = subscr->gprs.ptmsi;
	s.stored.ptmsi_sig = subscr->gprs.ptmsi_sig;
	s.stored.rai = subscr->gprs.rai;
	s.stored.gu_state = subscr->gprs.gu_state;
}

uint8_t osmo_l23_gprs_sim_cksn(void) {
	return s.key[KC_LEN] & 7;
}

static void store_key(struct osmocom_ms *ms) {
	if (s.kc && reader(ms))
		(void)job(ms, SIM_JOB_UPDATE_BINARY, EF_KCGPRS, done, s.key, KCGPRS_LEN);
}

void osmo_l23_gprs_sim_forget_key(struct osmocom_ms *ms) {
	if (osmo_l23_gprs_sim_cksn() == CKSN_NONE)
		return;
	s.key[KC_LEN] = CKSN_NONE;
	store_key(ms);
}

/* SRES and Kc */
static void on_authenticated(struct osmocom_ms *ms, struct msgb *msg) {
	const uint8_t *data = answered(msg, 4 + KC_LEN);
	uint8_t sres[4];

	if (!data) {
		LOGP(DGMM, LOGL_NOTICE, "The SIM did not authenticate for GPRS\n");
		done(ms, msg);
		return;
	}
	memcpy(sres, data, sizeof(sres));
	memcpy(s.key, data + sizeof(sres), KC_LEN);
	done(ms, msg);
	s.key[KC_LEN] = s.auth_seq;
	store_key(ms);
	(void)modem_gmm_gmmreg_sim_auth_rsp(ms, sres, s.key, KC_LEN);
}

int osmo_l23_gprs_sim_authenticate(struct osmocom_ms *ms, uint8_t key_seq, const uint8_t *rand) {
	if (!reader(ms))
		return gsm_subscr_generate_kc(ms, key_seq, rand, false);
	s.auth_seq = key_seq & 7;
	return job(ms, SIM_JOB_RUN_GSM_ALGO, 0, on_authenticated, rand, 16);
}
