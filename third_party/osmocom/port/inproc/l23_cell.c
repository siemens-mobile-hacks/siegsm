/* SPDX-License-Identifier: MIT */
/*
 * The serving cell, its system information and the neighbours for the cell monitor
 * (api/osmo_l23_cell.h): layer23's cell selection (gsm322_cellsel: the selected cell, its CGI,
 * its system information, C1 and C2, the neighbour list), its radio resource (gsm48_rrlayer:
 * the dedicated channel, ciphering, the timing advance and power ordered) and the receive
 * statistics the L1CTL callbacks keep. The lists behind them change and are freed in the app's
 * thread, so that thread copies them after each turn of its loop (l23_status.c) and the readers
 * take the last copy.
 */
#include <errno.h>
#include <pthread.h>
#include <string.h>

#include <osmocom/bb/common/ms.h>
#include <osmocom/bb/common/vty.h>
#include <osmocom/bb/mobile/gsm322.h>
#include <osmocom/bb/mobile/gsm48_mm.h>
#include <osmocom/bb/mobile/gsm48_rr.h>
#include <osmocom/core/linuxlist.h>
#include <osmocom/gsm/gsm23003.h>
#include <osmocom/gsm/gsm_utils.h>

#include <siegsm/l23/osmo_l23_cell.h>

/* The RF scan table's band of a channel in L1CTL's numbering (the PCS channels carry bit 15). */
static uint8_t band_of(uint16_t arfcn) {
	enum gsm_band band = GSM_BAND_900;

	if (gsm_arfcn2band_rc(arfcn, &band) != 0)
		return L23_BAND_NONE;
	switch (band) {
	case GSM_BAND_850:
		return L23_BAND_GSM850;
	case GSM_BAND_1800:
		return L23_BAND_DCS1800;
	case GSM_BAND_1900:
		return L23_BAND_PCS1900;
	case GSM_BAND_900:
		return L23_BAND_GSM900;
	default:
		return L23_BAND_NONE;
	}
}

/* The neighbours of a dedicated channel: the measurement results the SACCH reports are built
 * from (sorted by ARFCN there), the ones with a level first. */
static unsigned meas_neighbours(const struct gsm48_rr_meas *m, struct l23_cell *out) {
	unsigned n = 0;

	for (unsigned i = 0; i < m->nc_num && i < 32u; i++) {
		if (m->nc_rxlev_dbm[i] == -128)
			continue;
		struct l23_neigh *nb = &out->neigh[n++];

		nb->arfcn = m->nc_arfcn[i] & ~ARFCN_PCS;
		nb->band = band_of(m->nc_arfcn[i]);
		nb->bsic = m->nc_bsic[i];
		nb->level_dbm = m->nc_rxlev_dbm[i];
		nb->sync = 1;
		if (n == L23_CELL_NEIGH_MAX)
			break;
	}
	return n;
}

/* The neighbours of an idle phone: the cell selection's list, strongest first. */
static unsigned idle_neighbours(struct gsm322_cellsel *cs, struct l23_cell *out) {
	struct gsm322_neighbour *nb;
	unsigned n = 0;

	llist_for_each_entry(nb, &cs->nb_list, entry) {
		if (nb->state == GSM322_NB_NOT_SUP || nb->state == GSM322_NB_NEW)
			continue;
		struct l23_neigh *o = &out->neigh[n++];

		o->arfcn = nb->arfcn & ~ARFCN_PCS;
		o->band = band_of(nb->arfcn);
		/* RLA_C is averaged once a full set of measurements is in (GSM322_NB_RLA_C on). */
		o->level_dbm = nb->state >= GSM322_NB_RLA_C ? nb->rla_c_dbm : -128;
		o->c12_valid = nb->c12_valid;
		o->c1 = nb->c1;
		o->c2 = nb->c2;
		const struct gsm48_sysinfo *si = cs->list[arfcn2index(nb->arfcn)].sysinfo;

		o->bsic = si ? si->bsic : 0xFF;
		o->sync = nb->state == GSM322_NB_SYSINFO;
		if (n == L23_CELL_NEIGH_MAX)
			break;
	}
	/* Strongest first: insertion sort of the few entries. */
	for (unsigned i = 1; i < n; i++) {
		struct l23_neigh v = out->neigh[i];
		unsigned j = i;

		while (j > 0 && out->neigh[j - 1].level_dbm < v.level_dbm) {
			out->neigh[j] = out->neigh[j - 1];
			j--;
		}
		out->neigh[j] = v;
	}
	return n;
}

static int read_cell(struct l23_cell *out) {
	struct osmocom_ms *ms;
	struct gsm322_cellsel *cs;
	struct gsm48_rrlayer *rr;
	const struct gsm48_sysinfo *si;

	/* Before the app's main() the list is all zero, not yet its own head. */
	if (!ms_list.next || llist_empty(&ms_list))
		return -ENOTCONN;
	ms = llist_first_entry(&ms_list, struct osmocom_ms, entity);
	if (!ms->started)
		return -ENOTCONN;
	cs = &ms->cellsel;
	rr = &ms->rrlayer;
	memset(out, 0, sizeof(*out));
	out->band = L23_BAND_NONE;
	out->bsic = 0xFF;
	out->level_dbm = -128;
	out->ms_txpwr_max_cch = -128;
	out->rxlev_acc_min_db = -128;
	out->t3212 = -1;
	out->ccch_conf = 0xFF;
	out->ncc_permitted = 0xFF;
	out->tx_power = -128;

	out->cs_state = (uint8_t)cs->state;
	out->mm_state = (uint8_t)ms->mmlayer.substate;

	if (cs->selected) {
		out->selected = 1;
		out->arfcn = cs->sel_arfcn & ~ARFCN_PCS;
		out->band = band_of(cs->sel_arfcn);
		si = &cs->sel_si;
		out->bsic = si->bsic;
		out->mcc = cs->sel_cgi.lai.plmn.mcc;
		out->mnc = cs->sel_cgi.lai.plmn.mnc;
		out->mnc_3_digits = cs->sel_cgi.lai.plmn.mnc_3_digits;
		out->lac = cs->sel_cgi.lai.lac;
		out->cell_id = cs->sel_cgi.cell_identity;
		out->si = (si->si1 ? L23_SI(1) : 0) | (si->si2 ? L23_SI(2) : 0) |
		          (si->si3 ? L23_SI(3) : 0) | (si->si4 ? L23_SI(4) : 0) |
		          (si->si5 ? L23_SI(5) : 0) | (si->si6 ? L23_SI(6) : 0) |
		          (si->si13 ? L23_SI(13) : 0);
		out->level_dbm = cs->rla_c_dbm;
		out->c12_valid = cs->c12_valid;
		out->c1 = cs->c1;
		out->c2 = cs->c2;
		if (si->si3) {
			out->ms_txpwr_max_cch = si->ms_txpwr_max_cch;
			out->cell_resel_hyst_db = si->cell_resel_hyst_db;
			out->neci = si->neci;
			out->acs = si->acs;
			out->attach_allowed = si->att_allowed;
		}
		if (si->si3 || si->si4) {
			out->rxlev_acc_min_db = si->rxlev_acc_min_db;
			out->ccch_conf = si->ccch_conf;
			out->cell_barred = si->cell_barr;
		}
		if (si->si4)
			out->t3212 = si->t3212;
		if (si->si2 || si->si6)
			out->ncc_permitted = si->nb_ncc_permitted_si2 | si->nb_ncc_permitted_si6;
		out->gprs = si->si13;
	}

	if (rr->dm_est) {
		const struct gsm48_rr_cd *cd = &rr->cd_now;

		out->dm = 1;
		out->chan_nr = cd->chan_nr;
		out->tsc = cd->tsc;
		out->hopping = cd->h;
		out->maio = cd->maio;
		out->hsn = cd->hsn;
		out->cipher = rr->cipher_on;
		out->cipher_alg = rr->cipher_on ? rr->cipher_type + 1u : 0u;
		out->ta = cd->ind_ta;
		out->tx_power = (int8_t)cd->ind_tx_power;
	}

	out->meas_frames = ms->meas.frames;
	out->meas_snr = ms->meas.snr;
	out->meas_berr = ms->meas.berr;
	out->meas_rxlev = ms->meas.rxlev;

	out->neigh_n = (uint8_t)(rr->dm_est ? meas_neighbours(&rr->meas, out) :
	                          idle_neighbours(cs, out));
	return 0;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct l23_cell latest;
static int latest_rc = -ENOTCONN;

void osmo_l23_cell_update(void) {
	struct l23_cell now;
	int rc = read_cell(&now);

	pthread_mutex_lock(&lock);
	latest_rc = rc;
	if (rc == 0)
		latest = now;
	pthread_mutex_unlock(&lock);
}

int osmo_l23_cell(struct l23_cell *out) {
	pthread_mutex_lock(&lock);
	int rc = latest_rc;
	if (rc == 0)
		*out = latest;
	pthread_mutex_unlock(&lock);
	return rc;
}
