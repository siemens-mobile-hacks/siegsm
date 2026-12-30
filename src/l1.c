/* SPDX-License-Identifier: MIT */
/*
 * services/telephony: layer 1 as OsmocomBB's layer23 sees it, on the in-process L1CTL
 * transport. layer23's requests arrive on its own thread through osmo_l1ctl_inproc's sink and
 * go to platform/gsm-l1 as gsm_l1 requests; the layer's indications come back on the layer's
 * worker thread and are turned into L1CTL messages. The worker thread boots the layer and
 * runs its indications loop.
 *
 * Only what the layer runs is translated: the circuit-switched signalling of the mobile app
 * (reset, power measurement, cell search, CCCH mode, RACH, dedicated channels with their blocks
 * and ciphering, the traffic channel's FACCH and SACCH, neighbour measurements, the SIM).
 * Dedicated channels may hop. The speech frames of a traffic channel (TRAFFIC_REQ) are refused
 * with -ENOTSUP: the DSP carries speech itself.
 *
 * A scheduler reset (L1CTL_RES_T_SCHED, sent before every dedicated channel is established)
 * keeps the cell's sync and is only confirmed; a full reset goes to the layer.
 *
 * Serial lines:
 *   telephony: l1 start <0|-errno>
 *   telephony: l1 requests reset=<n> pm=<n> fbsb=<n> ccch_mode=<n> rach=<n> dm_est=<n> dm_rel=<n>
 *              data=<n> param=<n> crypto=<n> neigh_pm=<n> sim=<n> sched_resets=<n> | indications
 *              reset=<n> pm=<n> fbsb=<n> rach=<n> data_conf=<n> data_ind=<n> neigh_pm=<n>
 *   telephony: l1 rx calibration eelite afc=<hex> cell gain=<hex> rxlev=<n> | ... nominal <-errno>
 *              block <id> ..., in the report: the receive gains from the phone's EELITE or
 *              nominal ones, the serving cell's gain state and level
 *   telephony: l1 tx <on|off> power=<pcl> ta=<ta>, in the report: transmitting allowed, the
 *              dedicated channel's ordered power level and timing advance
 *   telephony: l1 afc start=<hex> temperature=<C>C correction=<n> mode=<0-3> <ok|why it stays
 *              4800>, in the report: the AFCVAL written for the last search (bit 15 the output
 *              enable), the VCXO temperature and the oscillator model's correction it came from,
 *              EEFULL 5437's output mode (0, 1 the curve; 2, 3 its fixed value); " trial=<n>"
 *              while a hardware test's offset is added to the correction (gsm_l1_afc_trial())
 *   (debug) telephony: fbsb <arfcn> afc start=... the same, before a search's try lines
 *   telephony: l1 afc track <camp|access|traffic|dedicated|packet|large|watch|now> state=<0b|0d|0e|0f|10|11> afc=<hex>
 *              base=<n> correction=<n>
 *              moved=<n> word=<Hz> samples=<n> gain=<n> period=<n> updates=<n>
 *              large=<n> timing=<ticks>/<n> frame_moves=<n> frame_moved=<ticks> start=<n>
 *              start_moves=<n> learn=<samples>/<count>/<fits> learn_cond=<hex>
 *              level_var=<n>: the AFC loop
 *              (doc/hw/gsm-l1-rf.md facts 45-46): when a camp starts it, when an access or a
 *              dedicated channel enters its state (0x0E, 0x10), after a measurement of
 *              150 Hz or more (at most one line in 10 s), every 5 minutes while camped, and in
 *              the report; afc the AFCVAL it wrote last, base the correction the
 *              search started from, moved how far the loop has taken it, word and samples the
 *              last update's mean frequency word and its count; timing the last downlink timing
 *              update, the camp's or the channel's (the mean timing word, TPU ticks, / its count), frame_moves and
 *              frame_moved the updates that moved a frame and by how many ticks in all
 *              (doc/hw/gsm-l1.md facts 26-27); start the correction the next search starts
 *              from and start_moves how often the learning moved it (gsm-l1-rf.md fact 47);
 *              learn the learning's samples since the start, EEFULL 5439's sample and fit counts,
 *              learn_cond its last conditions (7fd: a sample could be taken), level_var the
 *              serving level's variability (200-900, a sample needs 312 or less; fact 49)
 *   telephony: l1 afc learn saved eefull 5439 +0x34 count=<n> fits=<n> | l1 afc learn save
 *              failed <-errno>: a sample's sums written into the EEPROM as the stock writes them,
 *              or why not (-EINVAL: the block isn't as FW89 read or last wrote it, nothing
 *              written; -EIO: it didn't read back; later saves are then refused)
 *   telephony: l1 subrange <start|now|moved, from the next radio start> r7=<n> next=<n>
 *              range=<n>-<n> calibrated=<n> offset=<n> mean=<n> age=<n> window=<n>-<n>
 *              <camped|not camped> moves=<n> saved=<n> | l1 subrange <start|now>: <why none>, the Bright
 *              6PLA's crystal sub-range only (E71): at each radio start, in the report, when the
 *              camp's watch moves it (the next radio start takes it), and (debug) "watch" every
 *              10 minutes while camped
 *   telephony: l1 subrange saved eefull 5436 +0x12 = <n> | l1 subrange save of <n> failed
 *              <-errno>: a move written into the EEPROM as the stock writes it (the phone's next
 *              start takes it too), or why not (the move still applies at the next radio start)
 *   (debug) telephony: dm est chan <hex> arfcn <n> hopping=<n> tsc <n> (transmit on) | dm rel chan <hex>
 *              (transmit off): a dedicated channel's start and end
 *   telephony: l1 tx temperature=<K>K (<C>C) state=<0-2> <ok|why it is held at 0>, in the report:
 *              the board temperature's last reading and the ramp's temperature state
 *   telephony: l1 unsupported <type>, once per type
 *   telephony: l1 receive only: request <gsm_l1 type> refused, once per type (transmitting off)
 *   telephony: tch tn <n> tsc <n> tch_mode <n> | telephony: tch end facch=<n>/<n> sacch=<n>/<n>
 *              bad=<n> ta=<n> fn=<n> dtx=<n> neighbours=<searches that read a BSIC>/<all of them>
 *   (debug) telephony: fbsb <arfcn> fn=<n> result=<n> try=<n> ... [afc=<hex>] per try of a search
 *              (afc: the AFCVAL the AFC loop wrote after the try's FCCH) that found
 *              a cell or began a sweep, at most one search of each kind a minute; telephony:
 *              fbsb sweep ... sweeps=<k>, the sweeps since the last such line, at most one a
 *              minute (fbsb_sweep())
 *   (debug) telephony: pm scan <n> channels=<n> rxlev min=<n> max=<n> top <arfcn>/<rxlev> x3
 *              scans=<k>, the power scans since the last such line, at most one a minute
 *              (pm_levels_summary())
 */
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <l1ctl_proto.h>
#include <siegsm/l23/osmo_l1ctl_inproc.h>
#include <siegsm/l23/osmo_l23_sim.h>
#include <siegsm/gsm_l1.h>
#include <siegsm/port/l1hw.h>
#include <siegsm/sim.h>

#include <siegsm/l1.h>
#include "events.h"
#include "cbch.h"
#include "toolkit.h"

#define MSG_MAX 512
#define ARFCN_PCS 0x8000u /* layer23's flag on the PCS 1900 channels */
#define WORK_MS 1000

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static int started; /* 0 booting, 1 up, negative errno when the boot failed */
static uint32_t unsupported[64 / 32];
static uint32_t dropped;
static uint32_t neighbours_read, neighbour_searches; /* in this call or packet transfer */
static uint8_t dm_chan_nr; /* the dedicated channel, for the requests that don't name it */
/* Layer 1 left the cell the upper layers searched for, or may have: only a search tells again. */
static bool handed_over;
struct packet_channel {
	struct gsm_l1_assignment assignment;
	uint8_t tsc, tn;
	uint8_t ul, dl; /* the slot masks of the TBFs */
	uint8_t ref;    /* the uplink TBF's */
	struct osmo_l1ctl_usf usf;
};
/* The packet channel as it is, and as it is from pdch_start on while pdch_changes. */
static struct packet_channel pdch = {.tn = GSM_L1_PDCH_NONE}, pdch_next;
static bool pdch_changes;
static uint32_t pdch_start;
/* The packet assignment announced for the TBF configurations that follow. */
static struct {
	bool on, moves, carriers;
	uint32_t start_fn;
	struct gsm_l1_assignment assignment;
	uint8_t tsc;
} ordered;
static uint32_t param_start = UINT32_MAX; /* from when the advance, index and power ordered hold */
static uint32_t pdch_blocks, ul_blocks, ul_confs;
/* TS 44.060 uplink control message type 5. Keep every single-block
 * resource request visible, even after the initial access failed. */
static bool resource_request(const uint8_t *block, unsigned len) {
	return len == 23 && (block[0] >> 6) == 1 && (block[1] >> 2) == 5;
}

#define CHAN_PDCH 0xC0u /* RSL_CHAN_OSMO_PDCH: the packet channel's chan_nr (08.58's, Osmocom's) */
static unsigned int pm_parts; /* power scan parts in flight: layer23 is told "done" at the end */
/* The traffic with layer23, by message, for the report. */
static uint32_t reqs[11], inds[7], sims;
static atomic_int pin_tries = -1; /* CHV1 attempts left as the card last said, -1 unknown */
static atomic_int puk_tries = -1; /* the same for UNBLOCK CHV1 */
static atomic_int pin2_tries = -1, puk2_tries = -1; /* and for CHV2 */
static atomic_int pin_on = -1; /* the card asks for CHV1 at its start: 0, 1, -1 unknown */
static uint8_t reset_type; /* the reset type layer23 last asked for, echoed in the confirmation */
static uint32_t sched_resets; /* scheduler resets, confirmed without touching the layer */
/* A full reset while camped, held for the FBSB_REQ that follows (the cell the layer is on). */
static bool reset_held;
static unsigned int held_resets; /* the full resets the held one answers: the mobile app asks for
                                  * two in a row when a dedicated channel is released */
static struct gsm_l1_channel held_cell;
static uint8_t held_bsic;
static int16_t held_freq_err;
static uint32_t held_resyncs; /* the resets answered without a search */

#ifdef SIEGSM_DEBUG
/*
 * The cell's blocks around a packet channel's release (the worker's thread): the network
 * assigns a downlink TBF on the CCCH once the modem has none, and the built-in cell sends that
 * assignment once. A line at the release, then one for each cell block of the 160 frames after
 * it (b: BCCH, c: CCCH, i: an immediate assignment; upper case: its CRC failed).
 */
#define REL_WINDOW 160u
static volatile bool rel_watch;
static uint32_t rel_fn;
static uint32_t last_cell_fn;
static char last_cell_kind;
static uint32_t ccch_blocks, bcch_blocks, cell_bad, ia_count;
static uint32_t pages, packet_grants, last_page_fn;
static bool page_unlogged;
static uint32_t packet_refs[3];
static unsigned int packet_next;

/* Busy cells can rotate both device logs in minutes. Sample unrelated
 * traffic, but retain replies to the last three packet access bursts. */
static bool trace_packet_grant(const uint8_t *ref) {
	uint32_t value = (uint32_t)ref[0] << 16 | (uint32_t)ref[1] << 8 | ref[2];

	packet_grants++;
	return packet_grants <= 8 || packet_grants % 128 == 0 || rel_watch ||
	       value == packet_refs[0] || value == packet_refs[1] || value == packet_refs[2];
}

/* Observe only LAPDm metadata. A channel confirmation covers a
 * scheduled uplink block and does not establish reception by the BTS. */
static _Atomic bool trace_sdcch;
static void sdcch_trace(const char *event, uint32_t rx_fn, const uint8_t *block) {
	struct gsm_l1_channel cell;
	uint32_t frame, mid, commit, current = 0;
	if (block && ((block[0] >> 2) & 7u) != 3)
		return;
	trace_sdcch = true;
	(void)gsm_l1_camped(&cell, NULL, &current, NULL);
	gsm_l1_late_counts(&frame, &mid, &commit);
	printf("telephony: sdcch %s fn %lu rx %lu ctrl %02x late %lu/%lu/%lu\n",
	       event, (unsigned long)current, (unsigned long)rx_fn, block ? block[1] : 0,
	       (unsigned long)frame, (unsigned long)mid, (unsigned long)commit);
}

static bool cell_block(const struct gsm_l1_msg *ind) {
	return ind->data_ind.chan_nr == GSM_L1_CHAN_CCCH || ind->data_ind.chan_nr == GSM_L1_CHAN_BCCH;
}

static void release_mark(void) {
	uint32_t fn = 0;

	(void)gsm_l1_camped(&held_cell, &held_bsic, &fn, &held_freq_err);
	printf("telephony: gprs pdch off fn %u: the last cell block fn %u %c\n", (unsigned)fn,
	       (unsigned)last_cell_fn, last_cell_kind);
	rel_fn = fn;
	rel_watch = true;
}

static void cell_block_seen(const struct gsm_l1_msg *ind, uint8_t broadcast_tn) {
	uint32_t fn = ind->data_ind.fn;
	bool ccch = ind->data_ind.chan_nr == GSM_L1_CHAN_CCCH;
	bool bad = ind->data_ind.fire_crc == GSM_L1_CRC_BAD;
	char kind = ccch ? 'c' : 'b';
	const uint8_t *b = ind->data_ind.block;

	if (ccch)
		ccch_blocks++;
	else
		bcch_blocks++;
	if (bad) {
		cell_bad++;
		kind -= 'a' - 'A';
	}
	last_cell_fn = fn;
	last_cell_kind = kind;
	if (ccch && !bad && b[1] == 6) {
		/* A successful block-zero read where SDCCH/8 CBCH could have
		 * preempted it. Trace nonempty pages without subscriber IDs. */
		if (broadcast_tn && fn % 51u == 6 && fn % 408u < 204)
			printf("telephony: cbch pch fn %u tn %u\n", (unsigned)fn, broadcast_tn);
		if ((b[2] == 0x21 && ((b[5] & 7u) || b[6] == 0x17)) ||
		    b[2] == 0x22 || b[2] == 0x24) {
			pages++;
			last_page_fn = fn;
			page_unlogged = pages > 8 && pages % 128 != 0;
			if (!page_unlogged)
				printf("telephony: ccch page fn %u\n", (unsigned)fn);
		}
	}
	if (ccch && b[2] == 0x3f) { /* IMMEDIATE ASSIGNMENT */
		ia_count++;
		if (!bad) {
			kind = 'i';
			if (b[3] & 0x10u) { /* Dedicated mode or TBF, T/D flag */
				if (trace_packet_grant(b + 7))
					printf("telephony: packet assignment fn %u tn %u ref %02x%02x%02x\n",
					       (unsigned)fn, b[4] & 7u, b[7], b[8], b[9]);
			} else
				printf("telephony: circuit assignment fn %u ref %02x%02x%02x\n",
				       (unsigned)fn, b[7], b[8], b[9]);
		}
	}
	if (ccch && !bad && b[1] == 6 && b[2] == 0x39) /* IMMEDIATE ASSIGNMENT EXTENDED */
		printf("telephony: extended assignment fn %u refs %02x%02x%02x %02x%02x%02x\n",
		       (unsigned)fn, b[7], b[8], b[9], b[14], b[15], b[16]);
	if (ccch && !bad && b[1] == 6 && b[2] == 0x3a) /* IMMEDIATE ASSIGNMENT REJECT */
		printf("telephony: assignment reject fn %u refs %02x%02x%02x %02x%02x%02x %02x%02x%02x %02x%02x%02x\n",
		       (unsigned)fn, b[4], b[5], b[6], b[8], b[9], b[10], b[12], b[13], b[14], b[16], b[17], b[18]);
	if (rel_watch) {
		printf("telephony: cell fn %u %c %02x %02x %02x %02x %02x %02x %02x %02x\n", (unsigned)fn, kind,
		       b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
		if (fn - rel_fn >= REL_WINDOW)
			rel_watch = false;
	}
}
#endif

/* The AFC start value and where it came from (gsm_l1_rx_info). arfcn < 0: the report's line. */
static void print_afc(const char *tag, int arfcn) {
	struct gsm_l1_rx_info rx;

	gsm_l1_rx_info(&rx);
	int dc = rx.afc_dc;

	printf("telephony: %s ", tag);
	if (arfcn >= 0)
		printf("%d ", arfcn);
	printf("afc start=%04x temperature=%s%d.%dC correction=%ld mode=%u %s", rx.afc,
	       dc < 0 ? "-" : "", abs(dc) / 10, abs(dc) % 10, (long)rx.afc_correction, rx.afc_mode,
	       gsm_l1_afc_name(rx.afc_status));
	if (rx.afc_trial)
		printf(" trial=%ld", (long)rx.afc_trial);
	printf("\n");
}

/* The Bright 6PLA's sub-range (gsm_l1_subrange), on the E71 only: at each radio start, at a
 * move, in the report, and in debug builds every 10 minutes while camped. */
#define SUBRANGE_EVERY_S 600

static void print_subrange(const char *why) {
	struct gsm_l1_subrange_info s;

	gsm_l1_subrange(&s);
	if (s.status == GSM_L1_SUBRANGE_OFF)
		return;
	if (s.status != GSM_L1_SUBRANGE_OK) {
		printf("telephony: l1 subrange %s: %s\n", why, gsm_l1_subrange_name(s.status));
		return;
	}
	printf("telephony: l1 subrange %s r7=%u next=%u range=%u-%u calibrated=%u offset=%ld mean=%u "
	       "age=%u window=%u-%u %s moves=%lu saved=%u\n", why, s.applied, s.next, s.low, s.high,
	       s.calibrated, (long)s.offset, s.mean, s.age, s.window_low, s.window_high,
	       s.camped ? "camped" : "not camped", (unsigned long)s.moves, s.saved);
}

/* The AFC loop (gsm_l1_afc_track): when the camp starts it, every AFC_TRACK_EVERY_S while camped,
 * after a large measurement (at most one line in AFC_TRACK_LARGE_S) and in the report. */
#define AFC_TRACK_EVERY_S 300
#define AFC_TRACK_LARGE_S 10

static void print_track(const char *why, const struct gsm_l1_afc_track_info *t) {
	printf("telephony: l1 afc track %s state=%02x afc=%04x base=%ld correction=%ld moved=%ld word=%d "
	       "samples=%u gain=%u period=%u updates=%lu large=%lu timing=%d/%u frame_moves=%lu "
	       "frame_moved=%ld start=%ld start_moves=%lu learn=%lu/%u/%u learn_cond=%03x level_var=%u\n", why, t->state, t->afc, (long)t->base, (long)t->correction,
	       (long)(t->correction - t->base), t->x, t->samples, t->index, t->n,
	       (unsigned long)t->updates, (unsigned long)t->large,
	       t->timing, t->timing_samples, (unsigned long)t->timing_moves, (long)t->timing_moved,
	       (long)t->start, (unsigned long)t->start_moves, (unsigned long)t->learn_samples,
	       t->learn_count, t->learn_fits, t->learn_cond, t->learn_var);
}

static const char *track_channel(uint8_t state) {
	switch (state) {
		case GSM_L1_AFC_TRACK_ACCESS:
			return "access";
		case GSM_L1_AFC_TRACK_TRAFFIC:
			return "traffic";
		case GSM_L1_AFC_TRACK_DEDICATED:
			return "dedicated";
		case GSM_L1_AFC_TRACK_PACKET:
			return "packet";
		default:
			return NULL;
	}
}

static void afc_track_watch(void) {
	static uint8_t state;
	static uint32_t large, learn_saves;
	static int32_t learn_save_err;
	static time_t last, last_large;
	struct gsm_l1_afc_track_info t;
	time_t now = time(NULL);

	gsm_l1_afc_track(&t);
	bool camped = t.state == GSM_L1_AFC_TRACK_IDLE;
	const char *channel = track_channel(t.state);

	if (t.learn_saves != learn_saves) {
		learn_saves = t.learn_saves;
		printf("telephony: l1 afc learn saved eefull 5439 +0x34 count=%u fits=%u\n", t.learn_count,
		       t.learn_fits);
	}
	if (t.learn_save_err != learn_save_err) {
		learn_save_err = t.learn_save_err;
		if (t.learn_save_err)
			printf("telephony: l1 afc learn save failed %ld\n", (long)t.learn_save_err);
	}

	if (camped && state != t.state) {
		last = now;
		print_track("camp", &t);
	} else if (state != t.state && channel) {
		print_track(channel, &t);
	} else if (t.large != large && now - last_large >= AFC_TRACK_LARGE_S) {
		large = t.large;
		last_large = now;
		print_track("large", &t);
	} else if (camped && now - last >= AFC_TRACK_EVERY_S) {
		last = now;
		print_track("watch", &t);
	}
	state = t.state;
}

static void subrange_watch(void) {
	static uint32_t moves, saves;
	static int32_t save_err;
	static time_t last;
	struct gsm_l1_subrange_info s;
	time_t now = time(NULL);

	gsm_l1_subrange(&s);
	if (s.status != GSM_L1_SUBRANGE_OK)
		return;
	if (s.saves != saves) {
		saves = s.saves;
		printf("telephony: l1 subrange saved eefull 5436 +0x12 = %u\n", s.saved);
	}
	if (s.save_err != save_err) {
		save_err = s.save_err;
		if (s.save_err)
			printf("telephony: l1 subrange save of %u failed %ld\n", s.next, (long)s.save_err);
	}
	if (s.moves != moves) {
		moves = s.moves;
		last = now;
		print_subrange("moved, from the next radio start");
		return;
	}
#ifdef SIEGSM_DEBUG
	if (s.camped && now - last >= SUBRANGE_EVERY_S) {
		last = now;
		print_subrange("watch");
	}
#endif
}

/* ---- to layer23 ---- */

static void send_l23(uint8_t type, uint8_t flags, const void *data, size_t len) {
	uint8_t msg[sizeof(struct l1ctl_hdr) + MSG_MAX];
	struct l1ctl_hdr *h = (struct l1ctl_hdr *)msg;

	if (len > MSG_MAX)
		return;
	memset(h, 0, sizeof(*h));
	h->msg_type = type;
	h->flags = flags;
	memcpy(h->data, data, len);
	osmo_l1ctl_inproc_rx(msg, sizeof(*h) + len);
}

static void send_dl(uint8_t type, const struct gsm_l1_msg *ind) {
	struct {
		struct l1ctl_info_dl dl;
		uint8_t data[GSM_L1_BLOCK_BYTES];
	} __attribute__((packed)) m;

	memset(&m, 0, sizeof(m));
	m.dl.chan_nr = ind->data_ind.chan_nr;
	m.dl.link_id = ind->data_ind.link_id;
	m.dl.band_arfcn = htons(ind->data_ind.cell.arfcn |
	                        (ind->data_ind.cell.band == GSM_L1_BAND_PCS1900 ? ARFCN_PCS : 0));
	m.dl.frame_nr = htonl(ind->data_ind.fn % GSM_L1_HYPERFRAME);
	m.dl.rx_level = ind->data_ind.rx_level;
	m.dl.snr = ind->data_ind.snr;
	m.dl.num_biterr = ind->data_ind.num_biterr;
	/* Layer 23 counts loss and discards uncorrectable blocks at fire_crc >= 2. */
	m.dl.fire_crc = ind->data_ind.fire_crc == GSM_L1_CRC_OK ? 0 : 2;
	if (type == L1CTL_DATA_IND)
		memcpy(m.dl.payload, ind->data_ind.block, GSM_L1_BLOCK_BYTES);
	send_l23(type, 0, &m, type == L1CTL_DATA_IND ? sizeof(m) : sizeof(m.dl));
}

static uint16_t band_arfcn_of(uint8_t band, uint16_t arfcn) {
	return arfcn | (band == GSM_L1_BAND_PCS1900 ? ARFCN_PCS : 0);
}

/*
 * The last SI1, SI3, SI4 and SI13 of the serving cell's BCCH, given to the upper layers again
 * when the search they ask for after a packet channel's release is answered without one
 * (replay_bcch). They call a cell usable only with all four, and those come round-robin on the
 * BCCH over about a second: meanwhile a downlink assignment, on the AGCH or the packet channel,
 * is refused by their radio state machine (traced: the DNS answer to the query's TBF was lost
 * every time it came in that second). The cell did not change: the blocks are as valid as the
 * ones still coming.
 */
static struct gsm_l1_msg si_cache[4];
static bool si_have[4];
/* The worker fills the cache, layer23's thread replays it. Nothing is called with this held. */
static pthread_mutex_t si_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned int si_index(uint8_t type) {
	switch (type) {
	case 0x19: return 0; /* SI1 */
	case 0x1b: return 1; /* SI3 */
	case 0x1c: return 2; /* SI4 */
	case 0x00: return 3; /* SI13 */
	default: return 4;
	}
}

static void si_forget(void) {
	pthread_mutex_lock(&si_lock);
	memset(si_have, 0, sizeof(si_have));
	pthread_mutex_unlock(&si_lock);
}

static void si_keep(unsigned int i, const struct gsm_l1_msg *ind) {
	pthread_mutex_lock(&si_lock);
	si_cache[i] = *ind;
	si_have[i] = true;
	pthread_mutex_unlock(&si_lock);
}

static void replay_bcch(const struct gsm_l1_channel *cell, uint32_t fn) {
	for (unsigned int i = 0; i < 4; i++) {
		struct gsm_l1_msg m;

		pthread_mutex_lock(&si_lock);
		bool have = si_have[i] && si_cache[i].data_ind.cell.band == cell->band &&
		            si_cache[i].data_ind.cell.arfcn == cell->arfcn;
		if (have)
			m = si_cache[i];
		pthread_mutex_unlock(&si_lock);
		if (!have)
			continue;

		m.data_ind.fn = fn;
		send_dl(L1CTL_DATA_IND, &m);
	}
}

#ifdef SIEGSM_DEBUG
/* The search's lines (power scans, cell searches): the first at once, then at most one a minute
 * that sums up what came since, so a phone that searches for hours keeps its console. */
#define SEARCH_LINE_S 60

struct line_limit {
	bool printed;
	uint32_t at;
};

static bool line_due(struct line_limit *l) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	if (l->printed && (uint32_t)ts.tv_sec - l->at < SEARCH_LINE_S)
		return false;
	l->printed = true;
	l->at = (uint32_t)ts.tv_sec;
	return true;
}

/*
 * The power scans' levels, for a hardware log (whether any signal reaches the receiver), over
 * the scans since the last line:
 *   telephony: pm scan <n> channels=<n> rxlev min=<n> max=<n> top <arfcn>/<rxlev> x3 scans=<k>
 */
static uint32_t pm_scans, pm_held;
static struct line_limit pm_line;
static struct {
	uint32_t channels;
	uint8_t min, max, n_top;
	uint16_t top_arfcn[3];
	uint8_t top_rxlev[3];
} pm_levels;

static void pm_levels_add(uint16_t arfcn, uint8_t rxlev) {
	unsigned int i;

	if (pm_levels.channels == 0) {
		memset(&pm_levels, 0, sizeof(pm_levels));
		pm_levels.min = 0xFF;
	}
	pm_levels.channels++;
	if (rxlev < pm_levels.min)
		pm_levels.min = rxlev;
	if (rxlev > pm_levels.max)
		pm_levels.max = rxlev;
	/* A channel is in the top once, at its best level of the scans summed up. */
	for (i = 0; i < pm_levels.n_top && pm_levels.top_arfcn[i] != arfcn; i++)
		;
	if (i < pm_levels.n_top) {
		if (rxlev <= pm_levels.top_rxlev[i])
			return;
		for (; i + 1u < pm_levels.n_top; i++) {
			pm_levels.top_arfcn[i] = pm_levels.top_arfcn[i + 1];
			pm_levels.top_rxlev[i] = pm_levels.top_rxlev[i + 1];
		}
		pm_levels.n_top--;
	}
	for (i = 0; i < pm_levels.n_top && rxlev <= pm_levels.top_rxlev[i]; i++)
		;
	if (i == 3u)
		return;
	if (pm_levels.n_top < 3u)
		pm_levels.n_top++;
	for (unsigned int j = pm_levels.n_top - 1u; j > i; j--) {
		pm_levels.top_arfcn[j] = pm_levels.top_arfcn[j - 1];
		pm_levels.top_rxlev[j] = pm_levels.top_rxlev[j - 1];
	}
	pm_levels.top_arfcn[i] = arfcn;
	pm_levels.top_rxlev[i] = rxlev;
}

static void pm_levels_summary(void) {
	if (pm_levels.channels == 0)
		return;
	pm_scans++;
	pm_held++;
	if (!line_due(&pm_line))
		return;
	printf("telephony: pm scan %u channels=%u rxlev min=%u max=%u top %u/%u %u/%u %u/%u scans=%u\n",
	       (unsigned)pm_scans, (unsigned)pm_levels.channels, pm_levels.min, pm_levels.max,
	       pm_levels.top_arfcn[0], pm_levels.top_rxlev[0], pm_levels.top_arfcn[1], pm_levels.top_rxlev[1],
	       pm_levels.top_arfcn[2], pm_levels.top_rxlev[2], (unsigned)pm_held);
	pm_levels.channels = 0;
	pm_held = 0;
}

/*
 * The cell searches of the sweeps (a sweep lasts until a channel comes again) since the last
 * line:
 *   telephony: fbsb sweep <n> searches=<n> found=<n> notfound=<n> badsch=<n> timeout=<n>
 *              arfcns=<first>..<last> sweeps=<k>
 * Returns whether this search's tries are worth their lines: a cell found, or the sweep's first
 * search, each at most once a minute.
 */
static struct {
	uint32_t seen[1024 / 32];
	uint32_t sweep, searches, results[4]; /* the sweeps since the last line */
	uint32_t sweeps;
	bool in_sweep;
	uint16_t first, last;
	struct line_limit line, found_tries, sweep_tries;
} fbsb;

static void fbsb_sweep_end(void) {
	fbsb.sweeps++;
	fbsb.in_sweep = false;
	memset(fbsb.seen, 0, sizeof(fbsb.seen));
	if (!line_due(&fbsb.line))
		return;
	printf("telephony: fbsb sweep %u searches=%u found=%u notfound=%u badsch=%u timeout=%u "
	       "arfcns=%u..%u sweeps=%u\n",
	       (unsigned)fbsb.sweep, (unsigned)fbsb.searches, (unsigned)fbsb.results[0],
	       (unsigned)fbsb.results[1], (unsigned)fbsb.results[2], (unsigned)fbsb.results[3],
	       fbsb.first, fbsb.last, (unsigned)fbsb.sweeps);
	memset(fbsb.results, 0, sizeof(fbsb.results));
	fbsb.searches = fbsb.sweeps = 0;
}

static bool fbsb_sweep(uint16_t arfcn, uint8_t result) {
	const unsigned int ch = arfcn % 1024u;
	const uint32_t bit = 1u << (ch % 32u);

	if (fbsb.in_sweep && (fbsb.seen[ch / 32u] & bit))
		fbsb_sweep_end();
	const bool first = !fbsb.in_sweep;

	if (first) {
		fbsb.in_sweep = true;
		fbsb.sweep++;
		fbsb.first = (uint16_t)ch;
	}
	fbsb.seen[ch / 32u] |= bit;
	fbsb.last = (uint16_t)ch;
	fbsb.results[result < 4 ? result : 3]++;
	fbsb.searches++;
	if (result == 0)
		return line_due(&fbsb.found_tries);
	return first && line_due(&fbsb.sweep_tries);
}
#endif

/* The search's confirmation to layer23: the cell, its BSIC, a frame number and the frequency
 * error (0 found, 1 not found, 2 bad SCH, 3 timeout). */
static void send_fbsb_conf(const struct gsm_l1_channel *cell, uint8_t bsic, uint32_t fn,
                           int16_t freq_err, uint8_t result) {
	struct {
		struct l1ctl_info_dl dl;
		struct l1ctl_fbsb_conf sb;
	} __attribute__((packed)) m;

	memset(&m, 0, sizeof(m));
	m.dl.band_arfcn = htons(band_arfcn_of(cell->band, cell->arfcn));
	m.dl.frame_nr = htonl(fn % GSM_L1_HYPERFRAME);
	/* Hz, as OsmocomBB's layer 1 gives it (ANGLE_TO_FREQ); the FCCH word is Hz already */
	m.sb.initial_freq_err = htons((uint16_t)freq_err);
	m.sb.result = result == GSM_L1_FBSB_OK ? 0 : result == GSM_L1_FBSB_NOT_FOUND ? 1 : 2;
	m.sb.bsic = bsic;
	send_l23(L1CTL_FBSB_CONF, 0, &m, sizeof(m));
}

/* The packet channel's counters as they stand when it goes (the channel is reset after). */
static void pdch_end_report(void) {
	struct gsm_l1_pdch_trace t;

	gsm_l1_pdch_trace(&t);
	printf("telephony: pdch end armed=%lu read=%lu lost=%lu rts=%lu ul_req=%lu tx=%lu control=%lu "
	       "tx_late=%lu tx_full=%lu refused=%lu/%lu/%lu rejected=%lu tx_busy=%lu tx_fail=%lu "
	       "last fn=%lu+%lu status=%04x selected=%lu/%lu ptcch=%lu/%lu neighbours=%lu/%lu\n", (unsigned long)t.armed, (unsigned long)t.read,
	       (unsigned long)t.lost, (unsigned long)t.rts, (unsigned long)t.ul_req, (unsigned long)t.tx,
	       (unsigned long)t.tx_control, (unsigned long)t.tx_late, (unsigned long)t.tx_full,
	       (unsigned long)t.arm_busy, (unsigned long)t.arm_setup, (unsigned long)t.arm_refused,
	       (unsigned long)t.rejected, (unsigned long)t.tx_busy, (unsigned long)t.tx_fail,
	       (unsigned long)t.last_fn, (unsigned long)t.read_offset, t.last_status,
	       (unsigned long)(t.tx - t.tx_control), (unsigned long)t.tx_staged, (unsigned long)t.ptcch_ta,
	       (unsigned long)t.ptcch_tx, (unsigned long)neighbours_read, (unsigned long)neighbour_searches);
	neighbours_read = neighbour_searches = 0;
}

static int queue(const struct gsm_l1_msg *req);
static pthread_mutex_t radio_lock = PTHREAD_MUTEX_INITIALIZER; /* the session vs the requests */

/* Worker-owned. Serialize SI4 updates with the layer23 producer of the
 * single-writer request ring. Retry a refused change on the next SI4. */
static bool cbch_active;
static uint8_t cbch_tsc, cbch_tn;

static void configure_cbch(const struct gsm_l1_msg *ind) {
	struct gsm_l1_msg cfg = {.type = GSM_L1_CBCH_REQ};
	cfg.cbch.cell = ind->data_ind.cell;
	cfg.cbch.enabled = cbch_si4(ind->data_ind.block, cfg.cbch.cell.arfcn, &cfg.cbch.tsc);
	cfg.cbch.tn = ind->data_ind.block[14] & 7u;
	if (cbch_active == cfg.cbch.enabled &&
	    (!cbch_active || (cbch_tsc == cfg.cbch.tsc && cbch_tn == cfg.cbch.tn)))
		return;
	pthread_mutex_lock(&radio_lock);
	if (!queue(&cfg)) {
		cbch_active = cfg.cbch.enabled;
		cbch_tsc = cfg.cbch.tsc;
		cbch_tn = cfg.cbch.tn;
	}
	pthread_mutex_unlock(&radio_lock);
}

/* The held reset goes to the layer after all: another request came before the search, or the
 * search is for another cell. One reset of the layer answers them all; the others get their
 * confirmations here. */
static void flush_reset(void) {
	struct gsm_l1_msg m;

	if (!reset_held)
		return;
	reset_held = false;
	memset(&m, 0, sizeof(m));
	m.type = GSM_L1_RESET_REQ;
	(void)queue(&m);
	for (unsigned int i = 1; i < held_resets; i++)
		send_l23(L1CTL_RESET_CONF, 0, &(struct l1ctl_reset){.type = reset_type},
		         sizeof(struct l1ctl_reset));
	held_resets = 0;
}

static void on_ind(void *ctx, const struct gsm_l1_msg *ind) {
	(void)ctx;
	if ((unsigned int)(ind->type - GSM_L1_RESET_CONF) < sizeof(inds) / sizeof(inds[0]))
		inds[ind->type - GSM_L1_RESET_CONF]++;
	/* The packet channel's traffic after its release is not the stack's: it has left packet
	 * transfer, and a request or block of the channel it has given up draws an error line a
	 * frame long from its radio FSM (traced: forty after a resync, and the console's time is
	 * the stack's). */
	if (pdch.tn == GSM_L1_PDCH_NONE &&
	    (ind->type == GSM_L1_PDCH_RTS_IND || ind->type == GSM_L1_PDCH_DL_IND || ind->type == GSM_L1_PDCH_UL_CONF))
		return;
	switch (ind->type) {
	case GSM_L1_RESET_CONF: {
		struct l1ctl_reset res = {.type = reset_type};

		send_l23(L1CTL_RESET_CONF, 0, &res, sizeof(res));
		break;
	}
	case GSM_L1_PM_IND:
		if (ind->flags & GSM_L1_F_LAST && pm_parts > 0)
			pm_parts--;
		for (unsigned int i = 0; i < ind->pm_ind.n; i++) {
			struct l1ctl_pm_conf pm;

			pm.band_arfcn = htons(band_arfcn_of(ind->pm_ind.m[i].c.band, ind->pm_ind.m[i].c.arfcn));
			pm.pm[0] = pm.pm[1] = ind->pm_ind.m[i].rxlev;
#ifdef SIEGSM_DEBUG
			pm_levels_add(ind->pm_ind.m[i].c.arfcn, ind->pm_ind.m[i].rxlev);
#endif
			send_l23(L1CTL_PM_CONF, pm_parts == 0 && (ind->flags & GSM_L1_F_LAST) &&
			         i + 1u == ind->pm_ind.n ? L1CTL_F_DONE : 0, &pm, sizeof(pm));
		}
#ifdef SIEGSM_DEBUG
		if (pm_parts == 0 && (ind->flags & GSM_L1_F_LAST))
			pm_levels_summary();
#endif
		break;
	case GSM_L1_FBSB_CONF:
		if (ind->fbsb_conf.probe_token) {
			struct osmo_l1ctl_probe_result r = {
				.token = ind->fbsb_conf.probe_token,
				.carrier = ind->fbsb_conf.probe_carrier,
			};
			send_l23(L1CTL_FBSB_CONF, INPROC_IDLE_NEIGHBOUR, &r, sizeof(r));
#ifdef SIEGSM_DEBUG
			printf("telephony: idle neighbour %u fn %u carrier %d\n",
			       ind->fbsb_conf.cell.arfcn, (unsigned)ind->fbsb_conf.fn, (int)r.carrier);
#endif
			break;
		}
		/* A new search: another cell may use the same channel. */
		handed_over = false;
		si_forget();
		cbch_active = false;
		cbch_resync();
		send_fbsb_conf(&ind->fbsb_conf.cell, ind->fbsb_conf.bsic, ind->fbsb_conf.fn,
		               ind->fbsb_conf.freq_err, ind->fbsb_conf.result);
#ifdef SIEGSM_DEBUG
		/* the search's tries, from the layer's trace (the HAL test prints the same): FCCH
		 * start bit and tick, the TPU counter at the cut, the frames cut, SCH reads and the
		 * equalizer position. For a cell found, and for the first search of a sweep that
		 * finds none, each at most once a minute (fbsb_sweep()); the rest is in the sweep line. */
		if (!fbsb_sweep(ind->fbsb_conf.cell.arfcn, ind->fbsb_conf.result))
			break;
		if (ind->fbsb_conf.result == 0) {
			printf("telephony: serving arfcn %u bsic %u\n", ind->fbsb_conf.cell.arfcn, ind->fbsb_conf.bsic);
			page_unlogged = false;
		}
		print_afc("fbsb", ind->fbsb_conf.cell.arfcn);
		for (unsigned int i = 0; i < 8u; i++) {
			struct gsm_l1_fbsb_trace tr;

			if (!gsm_l1_fbsb_trace(i, &tr))
				break;
			printf("telephony: fbsb %u fn=%u result=%u try=%u gain=%04x start=%u q=%u f=%d tick=%u "
			       "counter=%u late=%u count=%u reads=%u pos=%d sch=%04x,%04x outcome=%u",
			       ind->fbsb_conf.cell.arfcn, (unsigned)ind->fbsb_conf.fn,
			       (unsigned)ind->fbsb_conf.result, i, tr.gain, tr.start, tr.fc_quality, tr.fc_freq,
			       tr.tick, tr.counter, tr.late, tr.count, tr.reads, tr.position, tr.result[0],
			       tr.result[1], tr.outcome);
			if (tr.afc)
				printf(" afc=%04x", tr.afc);
			printf("\n");
		}
#endif
		break;
	case GSM_L1_RACH_CONF: {
		struct l1ctl_info_dl dl;

		if (ind->flags & GSM_L1_F_DROPPED) {
#ifdef SIEGSM_DEBUG
			printf("telephony: rach fn %u dropped: access ended\n",
			       (unsigned)ind->rach_conf.fn);
#endif
			break;
		}
#ifdef SIEGSM_DEBUG
		unsigned int fn = ind->rach_conf.fn;
		unsigned int t3 = fn % 51u;
		unsigned int ra = ind->rach_conf.ra;
		unsigned int ref = (ra << 16) | (((fn / 1326u) % 32u) << 11) | (t3 << 5) | (fn % 26u);
		if ((ra & 0xf0u) == 0x70u) {
			packet_refs[packet_next] = ref;
			packet_next = (packet_next + 1u) % 3u;
		}
		if (page_unlogged && (ra & 0xe0u) == 0x80u) {
			printf("telephony: ccch page fn %u\n", (unsigned)last_page_fn);
			page_unlogged = false;
		}
		printf("telephony: rach fn %u ra %02x ref %06x\n", fn, ra, ref);
#endif
		memset(&dl, 0, sizeof(dl));
		dl.frame_nr = htonl(ind->rach_conf.fn % GSM_L1_HYPERFRAME);
		bool packet = (ind->rach_conf.ra & 0xF0u) == 0x70u;
		send_l23(L1CTL_RACH_CONF, packet ? INPROC_PACKET_RACH : 0, &dl, sizeof(dl));
		break;
	}
	case GSM_L1_TCH_PERIOD_IND:
		send_l23(L1CTL_TRAFFIC_IND, INPROC_TCH_PERIOD, &ind->tch_period_chan, 1);
		break;
	case GSM_L1_DATA_CONF:
#ifdef SIEGSM_DEBUG
		if (trace_sdcch && !(ind->data_conf.link_id & GSM_L1_LINK_SACCH) &&
		    !gsm_l1_traffic(ind->data_conf.chan_nr))
			sdcch_trace("conf", 0, NULL);
#endif
		send_dl(L1CTL_DATA_CONF, ind);
		break;
	case GSM_L1_DATA_IND:
		if (ind->data_ind.chan_nr == GSM_L1_CHAN_CBCH4 ||
		    (ind->data_ind.chan_nr & 0xf8u) == GSM_L1_CHAN_CBCH8) {
			uint32_t fn = ind->data_ind.fn;
			int skip = cbch_block(fn, ind->data_ind.fire_crc == GSM_L1_CRC_OK,
			                      ind->data_ind.block);
			if (skip >= 0 && cbch_active && fn % 408u < 153u) {
				struct gsm_l1_msg update = {.type = GSM_L1_CBCH_REQ};
				update.cbch.cell = ind->data_ind.cell;
				update.cbch.tn = cbch_tn;
				update.cbch.tsc = cbch_tsc;
				update.cbch.skip_fn = fn;
				update.cbch.skip_pages = skip;
				pthread_mutex_lock(&radio_lock);
				(void)queue(&update);
				pthread_mutex_unlock(&radio_lock);
			}
#ifdef SIEGSM_DEBUG
			printf("telephony: cbch fn %u crc %u header %02x\n", (unsigned)ind->data_ind.fn,
			        ind->data_ind.fire_crc, ind->data_ind.block[0]);
#endif
			break;
		}
#ifdef SIEGSM_DEBUG
		if (cell_block(ind))
			cell_block_seen(ind, cbch_active ? cbch_tn : 0);
		else if (!gsm_l1_traffic(ind->data_ind.chan_nr) && !(ind->data_ind.link_id & GSM_L1_LINK_SACCH) &&
		         ind->data_ind.fire_crc == GSM_L1_CRC_OK)
			sdcch_trace("dl", ind->data_ind.fn, ind->data_ind.block);
#endif
		/* Only successfully decoded BCCH blocks may replace cached system information. */
		if (ind->data_ind.chan_nr == 0x80u && ind->data_ind.fire_crc == GSM_L1_CRC_OK) {
			unsigned int i = si_index(ind->data_ind.block[2]);

			if (i < 4) {
				si_keep(i, ind);
				if (i == 1)
					cbch_si3(ind->data_ind.block);
				else if (i == 2)
					configure_cbch(ind);
			}
		}
#ifdef SIEGSM_DEBUG
		/* the traffic channel's blocks: the layer's FACCH and SACCH handling, in both directions */
		if (gsm_l1_traffic(ind->data_ind.chan_nr))
			printf("telephony: tch dl %s fn %u crc %u: %02x %02x %02x %02x %02x %02x\n",
			       ind->data_ind.link_id & GSM_L1_LINK_SACCH ? "sacch" : "facch", (unsigned)ind->data_ind.fn,
			       ind->data_ind.fire_crc, ind->data_ind.block[0], ind->data_ind.block[1], ind->data_ind.block[2],
			       ind->data_ind.block[3], ind->data_ind.block[4], ind->data_ind.block[5]);
#endif
		send_dl(L1CTL_DATA_IND, ind);
		break;
	case GSM_L1_PDCH_DL_IND: {
		/* L1CTL_GPRS_DL_BLOCK_IND: the header, the measurement, the USF, the block (CS-1 through CS-4). */
		struct {
			struct l1ctl_gprs_dl_block_ind ind;
			uint8_t data[GSM_L1_PDCH_MAX];
		} __attribute__((packed)) m;

		memset(&m, 0, sizeof(m));
		m.ind.hdr.fn = htonl(ind->pdch_dl.fn);
		m.ind.hdr.tn = ind->pdch_dl.tn;
		m.ind.meas.rx_lev = ind->pdch_dl.rx_level;
		m.ind.meas.ber10k = htons((uint16_t)(ind->pdch_dl.num_biterr * 10000u / 456u));
		m.ind.meas.ci_cb = htons((uint16_t)(int16_t)(ind->pdch_dl.snr * 10));
		m.ind.usf = ind->pdch_dl.usf;
		memcpy(m.data, ind->pdch_dl.block, ind->pdch_dl.len);
#ifdef SIEGSM_DEBUG
		/* RLC/MAC control block without optional octets, Packet Paging Request. */
		if (ind->pdch_dl.len == 23 && (m.data[0] >> 6) == 1 && (m.data[1] >> 2) == 0x22)
			printf("telephony: PACCH page fn %u tn %u\n", (unsigned)ind->pdch_dl.fn, ind->pdch_dl.tn);
#endif
		send_l23(L1CTL_GPRS_DL_BLOCK_IND, 0, &m, sizeof(m) - sizeof(m.data) + ind->pdch_dl.len);
		if (pdch_blocks++ == 0 || (pdch_blocks & 0x3Fu) == 0)
			printf("telephony: gprs block fn %u tn %u usf %u crc %u\n", (unsigned)ind->pdch_dl.fn,
			       ind->pdch_dl.tn, ind->pdch_dl.usf, ind->pdch_dl.fire_crc);
		break;
	}
	case GSM_L1_PDCH_RTS_IND: {
		struct l1ctl_gprs_rts_ind rts;

		memset(&rts, 0, sizeof(rts));
		rts.fn = htonl(ind->pdch_rts.fn);
		rts.tn = ind->pdch_rts.tn;
		rts.usf = ind->pdch_rts.usf;
		send_l23(L1CTL_GPRS_RTS_IND, 0, &rts, sizeof(rts));
		break;
	}
	case GSM_L1_PDCH_UL_CONF: {
		struct {
			struct l1ctl_gprs_ul_block_cnf cnf;
			uint8_t data[GSM_L1_PDCH_MAX];
		} __attribute__((packed)) m;

		memset(&m, 0, sizeof(m));
		m.cnf.fn = htonl(ind->pdch_conf.fn);
		m.cnf.tn = ind->pdch_conf.tn;
		memcpy(m.data, ind->pdch_conf.block, ind->pdch_conf.len);
		send_l23(L1CTL_GPRS_UL_BLOCK_CNF, 0, &m, sizeof(m) - sizeof(m.data) + ind->pdch_conf.len);
		if (ul_confs++ == 0 || (ul_confs & 0xFu) == 0 ||
		    resource_request(ind->pdch_conf.block, ind->pdch_conf.len))
			printf("telephony: gprs ul block cnf fn %u tn %u\n", (unsigned)ind->pdch_conf.fn, ind->pdch_conf.tn);
		break;
	}
	case GSM_L1_HANDOVER_IND: {
		struct osmo_l1ctl_handover_ind r = {
			.event = ind->handover_ind.event,
			.fn = ind->handover_ind.fn,
			.frames = ind->handover_ind.frames,
			.ticks = ind->handover_ind.ticks,
		};

		printf("telephony: handover event %u fn %lu\n", r.event, (unsigned long)r.fn);
		send_l23(L1CTL_FBSB_CONF, INPROC_HANDOVER, &r, sizeof(r));
		break;
	}
	case GSM_L1_NEIGH_ID_IND: {
		struct osmo_l1ctl_neighbour_id r = {
			.arfcn = band_arfcn_of(ind->neigh_id.cell.band, ind->neigh_id.cell.arfcn),
			.bsic = ind->neigh_id.bsic,
		};

		neighbour_searches++;
		if (r.bsic != GSM_L1_BSIC_NONE)
			neighbours_read++;
		send_l23(L1CTL_FBSB_CONF, INPROC_NEIGHBOUR_ID, &r, sizeof(r));
		break;
	}
	case GSM_L1_NEIGH_PM_IND:
		for (unsigned int i = 0; i < ind->neigh_pm_ind.n; i++) {
			struct l1ctl_neigh_pm_ind pm;

			pm.band_arfcn = htons(band_arfcn_of(ind->neigh_pm_ind.cells[i].c.band,
			                                    ind->neigh_pm_ind.cells[i].c.arfcn));
			pm.pm[0] = pm.pm[1] = ind->neigh_pm_ind.cells[i].rxlev;
			pm.tn = ind->neigh_pm_ind.cells[i].tn;
			pm.padding = 0;
			send_l23(L1CTL_NEIGH_PM_IND, 0, &pm, sizeof(pm));
		}
		break;
	default:
		break;
	}
}

/* ---- from layer23 ---- */

/*
 * L1CTL's band_arfcn to the layer's band and ARFCN: the PCS 1900 channels carry bit 15, the
 * other bands are told apart by their ranges (GSM 900 0-124 and 975-1023, GSM 850 128-251, DCS 1800 512-885).
 */
static bool channel_of(uint16_t band_arfcn, struct gsm_l1_channel *c) {
	if (band_arfcn & ARFCN_PCS) {
		c->band = GSM_L1_BAND_PCS1900;
		c->arfcn = band_arfcn & ~ARFCN_PCS;
		return c->arfcn >= 512u && c->arfcn <= 810u;
	}
	c->arfcn = band_arfcn;
	if (gsm_l1_gsm900_arfcn(band_arfcn))
		c->band = GSM_L1_BAND_GSM900;
	else if (band_arfcn >= 128u && band_arfcn <= 251u)
		c->band = GSM_L1_BAND_GSM850;
	else if (band_arfcn >= 512u && band_arfcn <= 885u)
		c->band = GSM_L1_BAND_DCS1800;
	else
		return false;
	return true;
}

static bool assignment_of(uint8_t h, const struct l1ctl_h0 *fixed, const struct l1ctl_h1 *hop,
                          struct gsm_l1_assignment *out) {
	memset(out, 0, sizeof(*out));
	if (h == 0) {
		out->fixed = true;
		return channel_of(ntohs(fixed->band_arfcn), &out->carrier);
	}
	if (h != 1 || !hop->n || hop->n > 64 || hop->hsn > 63 || hop->maio >= hop->n)
		return false;
	for (unsigned int i = 0; i < hop->n; i++) {
		struct gsm_l1_channel c;
		if (!channel_of(ntohs(hop->ma[i]), &c) || (i && c.band != out->carrier.band))
			return false;
		out->carrier.band = c.band;
		out->ma[i] = c.arfcn;
	}
	out->count = hop->n;
	out->hsn = hop->hsn;
	out->maio = hop->maio;
	return true;
}

static bool same_carriers(const struct gsm_l1_assignment *a, const struct gsm_l1_assignment *b) {
	return a->fixed == b->fixed && a->count == b->count && a->hsn == b->hsn && a->maio == b->maio &&
	       a->carrier.band == b->carrier.band && a->carrier.arfcn == b->carrier.arfcn &&
	       !memcmp(a->ma, b->ma, a->count * sizeof(a->ma[0]));
}

/* The same to layer 1, which has no downlink TBFs. */
static bool same_order(const struct packet_channel *a, const struct packet_channel *b) {
	return same_carriers(&a->assignment, &b->assignment) && a->tsc == b->tsc && a->tn == b->tn &&
	       a->ul == b->ul && a->ref == b->ref && !memcmp(&a->usf, &b->usf, sizeof(a->usf));
}

static void packet_released(void) {
	pdch.tn = GSM_L1_PDCH_NONE;
	pdch.ul = pdch.dl = 0;
	pdch_changes = false;
	ordered.on = false;
	param_start = UINT32_MAX;
}

/* Whether the frame is still to come (TS 44.060 12.21's starting times are less than a minute away). */
static bool to_come(uint32_t start_fn) {
	struct gsm_l1_channel cell;
	uint8_t bsic;
	uint32_t fn = 0;

	if (start_fn >= GSM_L1_HYPERFRAME || !gsm_l1_camped(&cell, &bsic, &fn, NULL))
		return false;
	uint32_t ahead = (start_fn + GSM_L1_HYPERFRAME - fn % GSM_L1_HYPERFRAME) % GSM_L1_HYPERFRAME;

	return ahead && ahead < GSM_L1_HYPERFRAME / 2u;
}

/* A change whose frame has come is the channel. */
static void packet_change_done(void) {
	if (pdch_changes && !to_come(pdch_start)) {
		pdch = pdch_next;
		pdch_changes = false;
	}
}

static void note_unsupported(uint8_t type) {
	if (type < 64 && (unsupported[type / 32] & (1u << (type % 32))) == 0) {
		unsupported[type / 32] |= 1u << (type % 32);
		printf("telephony: l1 unsupported %u\n", type);
	}
}

static int queue(const struct gsm_l1_msg *req) {
	static uint32_t refused;
	int ret = gsm_l1_request(req);

	if (ret == 0 && req->type < sizeof(reqs) / sizeof(reqs[0]))
		reqs[req->type]++;
	if (ret == -ENOBUFS)
		dropped++;
	if (ret == -EPERM && req->type < 32 && !(refused & 1u << req->type)) {
		refused |= 1u << req->type;
		printf("telephony: l1 receive only: request %u refused\n", req->type);
	}
	return ret;
}

/* L1CTL's index space: the PCS 1900 channels follow ARFCN 1023. */
static uint16_t index2arfcn(unsigned int index) {
	return index < 1024u ? (uint16_t)index : (uint16_t)((index - 1024u + 512u) | ARFCN_PCS);
}

static unsigned int arfcn2index(uint16_t band_arfcn) {
	return band_arfcn & ARFCN_PCS ? (band_arfcn & ~ARFCN_PCS) + 512u : band_arfcn;
}

static bool measurable(uint16_t band_arfcn, struct gsm_l1_channel *c) {
	return channel_of(band_arfcn, c) && gsm_l1_pm_channel(c);
}

/*
 * A power scan over layer23's range, which is contiguous in its index space: the channels the
 * layer can measure go to it in runs of one band (each run is answered by its own indications),
 * the others are answered here at once with no signal, so that every ARFCN of the range is
 * accounted for. The "done" flag goes with the last result: the last run's, or the last of the
 * answers here when there is no run.
 */
static unsigned int pm_runs(unsigned int i, unsigned int end) {
	unsigned int runs = 0;
	struct gsm_l1_channel c, next;

	while (i <= end) {
		if (!measurable(index2arfcn(i), &c)) {
			i++;
			continue;
		}
		runs++;
		while (i < end && measurable(index2arfcn(i + 1u), &next) && next.band == c.band)
			i++;
		i++;
	}
	return runs;
}

static void pm_scan(uint16_t from, uint16_t to) {
	unsigned int i = arfcn2index(from), end = arfcn2index(to);
	unsigned int parts = pm_runs(i, end);
	struct gsm_l1_channel c, next;

	if (end < i)
		return;
	while (i <= end) {
		uint16_t arfcn = index2arfcn(i);
		struct l1ctl_pm_conf pm;
		struct gsm_l1_msg m;

		if (!measurable(arfcn, &c)) {
			pm.band_arfcn = htons(arfcn);
			pm.pm[0] = pm.pm[1] = 0;
			send_l23(L1CTL_PM_CONF, parts == 0 && i == end ? L1CTL_F_DONE : 0, &pm, sizeof(pm));
			i++;
			continue;
		}
		memset(&m, 0, sizeof(m));
		m.type = GSM_L1_PM_REQ;
		m.pm_req.band = c.band;
		m.pm_req.from = c.arfcn;
		m.pm_req.to = c.arfcn;
		while (i < end && measurable(index2arfcn(i + 1u), &next) && next.band == c.band) {
			i++;
			m.pm_req.to = next.arfcn;
		}
		i++;
		if (queue(&m) == 0)
			pm_parts++;
	}
}

/*
 * Radio off|on (l1_radio()): the worker stops layer 1 and starts it again under the
 * running stack. While it is off the stack's power scan waits unanswered (answered at once it
 * would scan again at once, for as long as the radio is off), a reset is confirmed here, the SIM
 * still works and every other request is refused. Back on, a scan that was waiting or cut off
 * is asked of the layer again; otherwise layer23 is told the cell is lost, and it searches again
 * (camped: a reselection; searching: the next channel).
 */
static atomic_bool radio_wanted = true;
static atomic_bool radio_up;  /* the layer's session runs (radio_lock) */
static bool pm_waiting;         /* a scan to ask again when the radio is back (radio_lock) */
static uint16_t pm_from, pm_to; /* the stack's last scan */

static int request(const uint8_t *msg, size_t len);

int l1_pin_tries(void) {
	return pin_tries;
}

int l1_puk_tries(void) {
	return puk_tries;
}

int l1_pin2_tries(void) {
	return pin2_tries;
}

int l1_puk2_tries(void) {
	return puk2_tries;
}

int l1_pin_on(void) {
	return pin_on;
}

/* The counters of CHV1, CHV2 and their UNBLOCKs, and whether CHV1 is on, in the answer to a SELECT
 * of the MF or a DF, or to STATUS (TS 11.11 9.2.1). */
static void note_pin_tries(const uint8_t *cmd, size_t n, const uint8_t *resp, int r) {
	static uint8_t before;
	bool directory = n == 5 && cmd[0] == 0xa0 &&
	                 (cmd[1] == 0xf2 || (cmd[1] == 0xc0 && before == 0xa4));

	if (directory && r >= 22 + 2 && (resp[r - 2] == 0x90 || resp[r - 2] == 0x91) &&
	    (resp[6] == 1 || resp[6] == 2)) {
		pin_tries = resp[18] & 0x0f;
		puk_tries = resp[19] & 0x0f;
		pin2_tries = resp[20] & 0x0f;
		puk2_tries = resp[21] & 0x0f;
		pin_on = !(resp[13] & 0x80);
	}
	before = n >= 2 ? cmd[1] : 0;
}

static void ask_tries(void) {
	static const uint8_t status[] = {0xa0, 0xf2, 0x00, 0x00, 22};
	uint8_t resp[22 + 2];

	pin_tries = puk_tries = pin2_tries = puk2_tries = pin_on = -1;
	note_pin_tries(status, sizeof(status), resp,
	               gsm_l1_sim(status, sizeof(status), resp, sizeof(resp)));
}

/* The answer to a command that gave the card a PIN or a PUK, whose tries are left (TS 11.11 9.4):
 * 98 04 leaves tries, 98 40 none. After any answer but success the card's own counters tell: one
 * that is no verdict, or none at all, may have cost a try too. */
static enum siegsm_pin_result chv_answer(atomic_int *left, uint8_t sw1, uint8_t sw2) {
	bool judged = sw1 == 0x98 && (sw2 == 0x04 || sw2 == 0x40);

	if (sw1 == 0x90 || sw1 == 0x91)
		return SIEGSM_PIN_OK;
	ask_tries();
	if (judged && sw2 == 0x40)
		*left = 0;
	return *left == 0 ? SIEGSM_PIN_BLOCKED : judged ? SIEGSM_PIN_WRONG : SIEGSM_PIN_ERROR;
}

static uint8_t tries_told(enum siegsm_pin_result result, int left) {
	return result != SIEGSM_PIN_OK && left > 0 ? (uint8_t)left : 0;
}

static atomic_int pin2_verdict = SIEGSM_PIN_ERROR;

enum siegsm_pin_result l1_pin2_verdict(uint8_t *tries) {
	enum siegsm_pin_result result = (enum siegsm_pin_result)pin2_verdict;

	*tries = tries_told(result, pin2_tries);
	return result;
}

/* What a PIN command did, for the application. */
static void chv_result(const uint8_t *cmd, size_t n, uint8_t sw1, uint8_t sw2) {
	enum siegsm_pin_result result;
	enum l23_sim_code code;

	if (n < 5 || cmd[0] != 0xa0 || cmd[2])
		return;
	switch (cmd[1] << 8 | cmd[3]) {
	case 0x2001: /* VERIFY CHV1 */
		result = chv_answer(&pin_tries, sw1, sw2);
		if (result == SIEGSM_PIN_OK)
			pin_tries = 3;
		siegsm_event_pin_result(result, tries_told(result, pin_tries));
		return;
	case 0x2c00: /* UNBLOCK CHV1, which P2 names 0 */
		result = chv_answer(&puk_tries, sw1, sw2);
		if (result == SIEGSM_PIN_OK) {
			pin_tries = 3;
			puk_tries = 10;
			pin_on = 1; /* TS 11.11 8.13 */
		}
		siegsm_event_puk_result(result, tries_told(result, puk_tries));
		return;
	case 0x2c02: /* UNBLOCK CHV2 */
		result = chv_answer(&puk2_tries, sw1, sw2);
		if (result == SIEGSM_PIN_OK) {
			pin2_tries = 3;
			puk2_tries = 10;
		}
		siegsm_event_code_result(L23_SIM_UNBLOCK_PIN2, result, tries_told(result, puk2_tries));
		return;
	case 0x2002: /* VERIFY CHV2 */
		result = chv_answer(&pin2_tries, sw1, sw2);
		if (result == SIEGSM_PIN_OK)
			pin2_tries = 3;
		pin2_verdict = result;
		return;
	case 0x2402: /* CHANGE CHV2 */
		result = chv_answer(&pin2_tries, sw1, sw2);
		if (result == SIEGSM_PIN_OK)
			pin2_tries = 3;
		siegsm_event_code_result(L23_SIM_CHANGE_PIN2, result, tries_told(result, pin2_tries));
		return;
	case 0x2401: /* CHANGE CHV1 */
		code = L23_SIM_CHANGE_PIN;
		break;
	case 0x2601: /* DISABLE CHV1 */
		code = L23_SIM_PIN_OFF;
		break;
	case 0x2801: /* ENABLE CHV1 */
		code = L23_SIM_PIN_ON;
		break;
	default:
		return;
	}
	result = chv_answer(&pin_tries, sw1, sw2);
	if (result == SIEGSM_PIN_OK) {
		pin_tries = 3;
		pin_on = code != L23_SIM_PIN_OFF;
	}
	siegsm_event_code_result(code, result, tries_told(result, pin_tries));
	/* Blocked here and not at the start: the user is asked for the PUK all the same. */
	if (result == SIEGSM_PIN_BLOCKED)
		osmo_l23_sim_pin_lost();
}

static int probe_from_l23(uint16_t serving, uint16_t target, uint32_t token) {
	struct gsm_l1_msg m = {.type = GSM_L1_FBSB_REQ};
	struct gsm_l1_channel cell;
	if (!channel_of(target, &m.fbsb_req.cell))
		return -EINVAL;
	m.fbsb_req.probe_token = token;
	pthread_mutex_lock(&radio_lock);
	int rc = -ENOTSUP;
	if (radio_up && !reset_held && pdch.tn == GSM_L1_PDCH_NONE &&
	    gsm_l1_camped(&cell, NULL, NULL, NULL) &&
	    serving == band_arfcn_of(cell.band, cell.arfcn) && gsm_l1_can_probe(m.fbsb_req.cell))
		rc = queue(&m) ? -EAGAIN : 0;
	pthread_mutex_unlock(&radio_lock);
	return rc;
}

static int handover_from_l23(const struct osmo_l1ctl_handover *h) {
	struct gsm_l1_msg m = {.type = GSM_L1_HANDOVER_REQ};

	m.handover.step = h->step;
	if (h->step == GSM_L1_HANDOVER_SYNC && !channel_of(h->arfcn, &m.handover.cell))
		return -EINVAL;
	m.handover.bsic = h->bsic;
	m.handover.timeout_frames = h->timeout_frames;
	m.handover.reference = h->reference;
	m.handover.until_advance = h->until_advance;
	m.handover.timing_advance = h->timing_advance;
	pthread_mutex_lock(&radio_lock);
	int rc = radio_up ? queue(&m) : -ENOTCONN;
	if (!rc && h->step == GSM_L1_HANDOVER_SYNC)
		handed_over = true;
	else if (!rc && h->step == GSM_L1_HANDOVER_RETURN)
		handed_over = false;
	pthread_mutex_unlock(&radio_lock);
	return rc;
}

static int paging_from_l23(const struct osmo_l1ctl_paging *p) {
	struct gsm_l1_msg m = {.type = GSM_L1_CBCH_REQ};
	if (!channel_of(p->arfcn, &m.cbch.cell))
		return -EINVAL;
	m.cbch.paging_update = true;
	m.cbch.period = p->period;
	m.cbch.combined = p->combined;
	m.cbch.protected_mf = p->protected_mf;
	m.cbch.paging_block = p->block;
	m.cbch.paging_extended = p->extended;
	pthread_mutex_lock(&radio_lock);
	int rc = queue(&m);
	pthread_mutex_unlock(&radio_lock);
	return rc;
}

static int from_l23(void *data, const uint8_t *msg, size_t len) {
	int ret;

	(void)data;
	pthread_mutex_lock(&lock);
	while (started == 0)
		pthread_cond_wait(&ready, &lock);
	pthread_mutex_unlock(&lock);
	if (started < 0)
		return -ENOTCONN;
	pthread_mutex_lock(&radio_lock);
	ret = request(msg, len);
	pthread_mutex_unlock(&radio_lock);
	return ret;
}

static int request_radio_off(const struct l1ctl_hdr *h, size_t n) {
	switch (h->msg_type) {
	case L1CTL_PM_REQ:
		if (n < sizeof(struct l1ctl_pm_req))
			return -EINVAL;
		pm_from = ntohs(((const struct l1ctl_pm_req *)h->data)->range.band_arfcn_from);
		pm_to = ntohs(((const struct l1ctl_pm_req *)h->data)->range.band_arfcn_to);
		pm_waiting = true;
		return 0;
	case L1CTL_RESET_REQ:
		if (n < sizeof(struct l1ctl_reset))
			return -EINVAL;
		send_l23(L1CTL_RESET_CONF, 0, h->data, sizeof(struct l1ctl_reset));
		return 0;
	default:
		return -ENETDOWN;
	}
}

_Static_assert(INPROC_TA_KEEP == GSM_L1_PDCH_TA_KEEP && INPROC_TA_NONE == GSM_L1_PDCH_TA_NONE &&
               INPROC_POWER_KEEP == GSM_L1_PDCH_POWER_KEEP, "layer 1 takes the same values");

/* The packet channel's orders; the log tells the changes (the network may repeat an advance in
 * every acknowledgement). */
static int packet_ptcch(const struct osmo_l1ctl_packet_ptcch *ptcch) {
	static uint8_t index = INPROC_TAI_NONE;
	struct gsm_l1_msg m = {.type = GSM_L1_PDCH_PARAM_REQ,
	                       .pdch_param = {.timing_advance = GSM_L1_PDCH_TA_KEEP,
	                                      .tx_power = GSM_L1_PDCH_POWER_KEEP,
	                                      .has_ptcch = true,
	                                      .ptcch = {.index = ptcch->index, .tn = ptcch->tn,
	                                                .wide = ptcch->wide}}};
	m.pdch_param.starts = to_come(param_start);
	m.pdch_param.start_fn = param_start;
	int rc = queue(&m);

	if (rc)
		return rc;
	if (index != ptcch->index)
		printf("telephony: gprs ta index %d tn %u\n",
		       ptcch->index == INPROC_TAI_NONE ? -1 : ptcch->index, ptcch->tn);
	index = ptcch->index;
	return 0;
}

static int pdch_param(const struct l1ctl_par_req *req, const struct osmo_l1ctl_packet_power *power) {
	static uint8_t ta = GSM_L1_PDCH_TA_NONE, max_power;
	struct gsm_l1_msg m = {.type = GSM_L1_PDCH_PARAM_REQ};

	m.pdch_param.timing_advance = (uint8_t)req->ta;
	m.pdch_param.tx_power = req->tx_power;
	if (power) {
		m.pdch_param.has_power = true;
		m.pdch_param.power.alpha = power->alpha;
		memcpy(m.pdch_param.power.gamma, power->gamma, sizeof(power->gamma));
		m.pdch_param.power.cell_alpha = power->cell_alpha;
		m.pdch_param.power.t_avg_w = power->t_avg_w;
		m.pdch_param.power.t_avg_t = power->t_avg_t;
		m.pdch_param.power.pb = power->pb;
		m.pdch_param.power.pc_meas_chan = power->pc_meas_chan;
		m.pdch_param.power.n_avg_i = power->n_avg_i;
	}
	m.pdch_param.starts = to_come(param_start);
	m.pdch_param.start_fn = param_start;
	int rc = queue(&m);
	if (rc)
		return rc;
	if (power && power->alpha != INPROC_POWER_KEEP)
		printf("telephony: gprs alpha %u\n", power->alpha);
	uint8_t new_ta = m.pdch_param.timing_advance == GSM_L1_PDCH_TA_KEEP ? ta : m.pdch_param.timing_advance;
	uint8_t new_power = req->tx_power == GSM_L1_PDCH_POWER_KEEP ? max_power : req->tx_power;

	if (new_ta != ta || new_power != max_power)
		printf("telephony: gprs ta %d pcl %u\n", new_ta == GSM_L1_PDCH_TA_NONE ? -1 : new_ta, new_power);
	ta = new_ta;
	max_power = new_power;
	return 0;
}

static int announce_assignment(const struct osmo_l1ctl_packet_assignment *a) {
	const struct packet_channel *channel;

	packet_change_done();
	channel = pdch_changes ? &pdch_next : &pdch;
	ordered.on = false;
	if (channel->tn == GSM_L1_PDCH_NONE)
		return -ENOTCONN;
	if (a->has_carriers) {
		struct l1ctl_h0 h0 = {.band_arfcn = htons(a->ma[0])};
		struct l1ctl_h1 h1 = {.hsn = a->hsn, .maio = a->maio, .n = a->n};

		for (unsigned int i = 0; i < a->n && i < 64; i++)
			h1.ma[i] = htons(a->ma[i]);
		if (!assignment_of(a->hopping, &h0, &h1, &ordered.assignment))
			return -EINVAL;
		if (!a->moves && (!same_carriers(&ordered.assignment, &channel->assignment) ||
		                  (a->tsc & 7u) != channel->tsc))
			return -EBUSY;
	}
	ordered.carriers = a->has_carriers;
	ordered.tsc = a->tsc & 7u;
	ordered.moves = a->moves;
	ordered.start_fn = a->start_fn;
	ordered.on = true;
	return 0;
}

static int configured(struct packet_channel *c, bool uplink, const struct l1ctl_gprs_dl_tbf_cfg_req *req,
                      const struct osmo_l1ctl_usf *usf) {
	if (uplink) {
		c->ul = req->slotmask;
		c->ref = req->tbf_ref;
		c->usf = *usf;
	} else {
		c->dl = req->slotmask;
	}
	uint8_t mask = c->ul | c->dl;

	/* The class 1 scheduler can service only one common timeslot. */
	if (mask & (mask - 1u))
		return -ENOTSUP;
	if (c->tn == GSM_L1_PDCH_NONE) {
		memset(&c->assignment, 0, sizeof(c->assignment));
		c->tsc = 0xFF;
	}
	/* Without a TBF the channel stays until its release: a poll may still be due on it. */
	if (mask)
		c->tn = gsm_l1_pdch_slot(mask, c->tn);
	return 0;
}

static int order_channel(const struct packet_channel *c, uint32_t start_fn, bool changes) {
	struct gsm_l1_msg m;

	memset(&m, 0, sizeof(m));
	m.type = GSM_L1_PDCH_REQ;
	m.pdch_req.assignment = c->assignment;
	m.pdch_req.tsc = c->tsc;
	m.pdch_req.tn = c->tn;
	/* A downlink TBF also needs uplink control acknowledgements. */
	m.pdch_req.uplink = c->tn != GSM_L1_PDCH_NONE;
	m.pdch_req.start_fn = start_fn;
	m.pdch_req.changes = changes;
	m.pdch_req.change_fn = changes ? pdch_start : UINT32_MAX;
	if (c->tn < 8 && c->ul && c->usf.slot[c->tn] < 8) {
		m.pdch_req.usf_assigned = true;
		m.pdch_req.ul_ref = c->ref;
		m.pdch_req.usf = c->usf.slot[c->tn];
	}
	return queue(&m);
}

/* A TBF configuration holds from its starting time on; until then the channel is as it was. */
static int configure_tbf(bool uplink, const struct l1ctl_gprs_dl_tbf_cfg_req *req,
                         const struct osmo_l1ctl_usf *usf) {
	uint32_t start_fn = ntohl(req->start_fn);
	int rc;

	packet_change_done();

	bool later = to_come(start_fn);
	struct packet_channel now = pdch, next = pdch_changes ? pdch_next : pdch;
	bool changes = later || pdch_changes;

	if (ordered.on && ordered.start_fn == start_fn) {
		struct packet_channel *c = later ? &next : &now;

		if (ordered.moves)
			c->ul = c->dl = 0;
		if (ordered.carriers) {
			c->assignment = ordered.assignment;
			c->tsc = ordered.tsc;
		}
		if (!later)
			next = now;
	}
	if (!later && (rc = configured(&now, uplink, req, usf)))
		return rc;
	if (changes && (rc = configured(&next, uplink, req, usf)))
		return rc;
	if (changes && !later && same_order(&now, &next) && now.dl == next.dl) {
		now = next;
		changes = false;
	}
	if (!later && (rc = order_channel(&now, start_fn, changes)))
		return rc;
	if (changes) {
		uint32_t from = later ? start_fn : pdch_start;

		/* Of two changes the later one: a grant in between would be the wrong one's. */
		if (later && pdch_changes && (pdch_start + GSM_L1_HYPERFRAME - start_fn) % GSM_L1_HYPERFRAME <
		                                     GSM_L1_HYPERFRAME / 2u)
			from = pdch_start;
		/* An order takes the first block after its start from the uplink. */
		bool known = later && from == start_fn && same_order(&next, pdch_changes ? &pdch_next : &now) &&
		             (!pdch_changes || from == pdch_start);
		if (!known && (rc = order_channel(&next, from, false)))
			return rc;
		pdch_start = from;
		pdch_next = next;
	}
	ordered.on = false;
	pdch = now;
	pdch_changes = changes;
	return 0;
}

static int request(const uint8_t *msg, size_t len) {
	const struct l1ctl_hdr *h = (const struct l1ctl_hdr *)msg;
	const uint8_t *p = h->data;
	size_t n = len - sizeof(*h);
	struct gsm_l1_msg m;

	if (!radio_up && h->msg_type != L1CTL_SIM_REQ)
		return request_radio_off(h, n);
	memset(&m, 0, sizeof(m));
	m.type = 0xFF;
	if (reset_held && h->msg_type != L1CTL_RESET_REQ && h->msg_type != L1CTL_FBSB_REQ)
		flush_reset();
	switch (h->msg_type) {
	case L1CTL_RESET_REQ: {
#ifdef SIEGSM_DEBUG
		trace_sdcch = false;
#endif
		const struct l1ctl_reset *req;

		if (n < sizeof(*req))
			return -EINVAL;
		req = (const struct l1ctl_reset *)p;
		reset_type = req->type;
		/* The scheduler reset keeps the sync: the layer's frame schedule is the layer's own,
		 * so there is nothing to reset but to confirm. */
		if (req->type == L1CTL_RES_T_SCHED) {
			sched_resets++;
			send_l23(L1CTL_RESET_CONF, 0, req, sizeof(*req));
			return 0;
		}
		/* A second full reset while one is held joins it. Given to the layer instead, as it was,
		 * the layer was reset and then told to be on the cell it was no longer on: the search
		 * that followed was answered without one, and nothing was received any more (the mobile
		 * app after its first location updating asks for two resets, then the search). */
		if (reset_held) {
			held_resets++;
			return 0;
		}
		flush_reset();
		/* The modem app re-syncs to the cell after every packet channel release (its GRR
		 * sends RESET_REQ and FBSB_REQ, for the CalypSo layer 1's sake), which here costs a
		 * search of half a second and more, for a cell the layer never lost. While camped the
		 * reset is held and the FBSB_REQ that follows, for the same cell, is answered at once
		 * (l1_fbsb_shortcut). */
		if (!handed_over && gsm_l1_camped(&held_cell, &held_bsic, NULL, &held_freq_err)) {
			reset_held = true;
			held_resets = 1;
			return 0;
		}
		m.type = GSM_L1_RESET_REQ;
		break;
	}
	case L1CTL_PM_REQ:
		if (n < sizeof(struct l1ctl_pm_req))
			return -EINVAL;
		pm_from = ntohs(((const struct l1ctl_pm_req *)p)->range.band_arfcn_from);
		pm_to = ntohs(((const struct l1ctl_pm_req *)p)->range.band_arfcn_to);
		pm_scan(pm_from, pm_to);
		return 0;
	case L1CTL_FBSB_REQ: {
		const struct l1ctl_fbsb_req *req = (const struct l1ctl_fbsb_req *)p;

		if (n < sizeof(*req) || !channel_of(ntohs(req->band_arfcn), &m.fbsb_req.cell))
			return -EINVAL;
		if (reset_held && m.fbsb_req.cell.band == held_cell.band &&
		    m.fbsb_req.cell.arfcn == held_cell.arfcn) {
			/* The cell the layer is on: the packet channel is released, the camp goes on, and
			 * the reset and the search are confirmed at once, with the cell's system
			 * information given again so that the upper layers call it usable at once. */
			struct gsm_l1_msg rel;
			uint32_t fn = 0;

			if (pdch.tn != GSM_L1_PDCH_NONE)
				pdch_end_report();
			reset_held = false;
			memset(&rel, 0, sizeof(rel));
			rel.type = GSM_L1_PDCH_REQ;
			rel.pdch_req.tsc = 0xFF;
			rel.pdch_req.tn = GSM_L1_PDCH_NONE;
			if (pdch.tn != GSM_L1_PDCH_NONE) {
#ifdef SIEGSM_DEBUG
				release_mark();
#endif
				(void)queue(&rel);
			}
			packet_released();
			struct l1ctl_reset res = {.type = reset_type};

			for (unsigned int i = 0; i < held_resets; i++)
				send_l23(L1CTL_RESET_CONF, 0, &res, sizeof(res));
			held_resets = 0;
			(void)gsm_l1_camped(&held_cell, &held_bsic, &fn, &held_freq_err);
			send_fbsb_conf(&held_cell, held_bsic, fn, held_freq_err, GSM_L1_FBSB_OK);
			replay_bcch(&held_cell, fn);
			held_resyncs++;
			return 0;
		}
		flush_reset();
		m.type = GSM_L1_FBSB_REQ;
		m.fbsb_req.ccch_mode = req->ccch_mode;
		m.fbsb_req.timeout_frames = ntohs(req->timeout);
		break;
	}
	case L1CTL_CCCH_MODE_REQ: {
		if (n < sizeof(struct l1ctl_ccch_mode_req))
			return -EINVAL;
		m.type = GSM_L1_CCCH_MODE_REQ;
		m.ccch_mode.mode = ((const struct l1ctl_ccch_mode_req *)p)->ccch_mode;
		int rc = queue(&m);
		if (!rc)
			send_l23(L1CTL_CCCH_MODE_CONF, 0, p, sizeof(struct l1ctl_ccch_mode_conf));
		return rc;
	}
	case L1CTL_RACH_REQ:
		if (n < sizeof(struct l1ctl_info_ul) + sizeof(struct l1ctl_rach_req))
			return -EINVAL;
		p += sizeof(struct l1ctl_info_ul);
		m.type = GSM_L1_RACH_REQ;
		m.rach_req.ra = ((const struct l1ctl_rach_req *)p)->ra;
		m.rach_req.offset = ntohs(((const struct l1ctl_rach_req *)p)->offset);
		m.rach_req.combined = ((const struct l1ctl_rach_req *)p)->combined;
		break;
	case L1CTL_DM_EST_REQ: {
		const struct l1ctl_dm_est_req *req;
		uint8_t chan_nr;

		if (n < sizeof(struct l1ctl_info_ul) + sizeof(*req))
			return -EINVAL;
		chan_nr = ((const struct l1ctl_info_ul *)p)->chan_nr;
		req = (const struct l1ctl_dm_est_req *)(p + sizeof(struct l1ctl_info_ul));
		struct gsm_l1_assignment assignment;
		if (!assignment_of(req->h, &req->h0, &req->h1, &assignment))
			return -EINVAL;
		if ((chan_nr & 0xF8u) == CHAN_PDCH) {
			/* The modem app establishes the packet channel this way (its PDCH
			 * Establish.Req), before it configures the TBFs on the timeslot. */
			memset(&m, 0, sizeof(m));
			m.type = GSM_L1_PDCH_REQ;
			m.pdch_req.tn = chan_nr & 7u;
			m.pdch_req.start_fn = UINT32_MAX;
			m.pdch_req.assignment = assignment;
			m.pdch_req.tsc = req->tsc & 7u;
			/* Before any TBF: a starting time still to come and the poll at it need the RTS_INDs. */
			m.pdch_req.uplink = true;
			int rc = queue(&m);
			if (rc)
				return rc;
			pdch_changes = false;
			ordered.on = false;
			param_start = UINT32_MAX;
			pdch.assignment = assignment;
			pdch.tsc = m.pdch_req.tsc;
			pdch.tn = m.pdch_req.tn;
			printf("telephony: gprs pdch tn %u tsc %u\n", m.pdch_req.tn, m.pdch_req.tsc);
			return 0;
		}
		if (gsm_l1_traffic(chan_nr) && !gsm_l1_channel_type(chan_nr, req->tch_mode))
			return -ENOTSUP;
		dm_chan_nr = chan_nr;
		if (gsm_l1_traffic(chan_nr))
			printf("telephony: tch tn %u tsc %u tch_mode %u\n", chan_nr & 7u, req->tsc & 7u, req->tch_mode);
		if (gsm_l1_half_rate(chan_nr))
			printf("telephony: tch/h tn %u sub %u\n", chan_nr & 7u, (chan_nr >> 3) & 1u);
#ifdef SIEGSM_DEBUG
		printf("telephony: dm est chan %02x arfcn %u hopping=%u tsc %u (transmit on)\n", chan_nr,
		       assignment.carrier.arfcn, assignment.count, req->tsc);
#endif
		m.type = GSM_L1_DM_EST_REQ;
		m.dm_est.assignment = assignment;
		m.dm_est.chan_nr = dm_chan_nr;
		m.dm_est.tsc = req->tsc;
		m.dm_est.tch_mode = req->tch_mode;
		break;
	}
	case L1CTL_DM_REL_REQ: {
#ifdef SIEGSM_DEBUG
		trace_sdcch = false;
#endif
		uint8_t chan_nr;

		if (n < sizeof(struct l1ctl_info_ul))
			return -EINVAL;
		chan_nr = ((const struct l1ctl_info_ul *)p)->chan_nr;
		if ((chan_nr & 0xF8u) == CHAN_PDCH) {
			/* the packet channel released: its TBFs end with it */
			memset(&m, 0, sizeof(m));
			m.type = GSM_L1_PDCH_REQ;
			m.pdch_req.tn = GSM_L1_PDCH_NONE;
			m.pdch_req.tsc = 0xFF;
			int rc = queue(&m);
			if (rc)
				return rc;
			if (pdch.tn != GSM_L1_PDCH_NONE)
				pdch_end_report();
			packet_released();
			printf("telephony: gprs pdch released\n");
#ifdef SIEGSM_DEBUG
			release_mark();
#endif
			return 0;
		}
		m.type = GSM_L1_DM_REL_REQ;
		m.dm_rel.chan_nr = chan_nr;
#ifdef SIEGSM_DEBUG
		printf("telephony: dm rel chan %02x (transmit off)\n", chan_nr);
#endif
		/* The request names no channel (layer23's has zeros there): the last one established. */
		if (gsm_l1_traffic(dm_chan_nr)) {
			/* the channel's counters as they stand (the layer keeps them until the next one) */
			struct gsm_l1_tch_trace t;

			gsm_l1_tch_trace(&t);
			printf("telephony: tch periods=%lu quality=%d first_bad=%lu errors=%u last_bad=%lu\n",
			       (unsigned long)t.periods, t.periods ? t.last_quality : -1, (unsigned long)t.first_bad,
			       t.first_errors, (unsigned long)t.last_bad);
			if (t.sacch_missing || t.sacch_crc)
				printf("telephony: sacch missing=%lu crc_bad=%lu\n",
				       (unsigned long)t.sacch_missing, (unsigned long)t.sacch_crc);
			printf("telephony: tch end facch=%lu/%lu sacch=%lu/%lu bad=%lu ta=%u fn=%lu dtx=%lu neighbours=%lu/%lu\n",
			       (unsigned long)t.facch_tx, (unsigned long)t.facch_rx, (unsigned long)t.sacch_tx,
			       (unsigned long)t.sacch_rx, (unsigned long)t.bad, t.ta, (unsigned long)t.fn,
			       (unsigned long)t.dtx, (unsigned long)neighbours_read, (unsigned long)neighbour_searches);
		}
		neighbours_read = neighbour_searches = 0;
		dm_chan_nr = 0;
		break;
	}
	case L1CTL_DATA_REQ:
		if (n < sizeof(struct l1ctl_info_ul) + GSM_L1_BLOCK_BYTES)
			return -EINVAL;
		m.type = GSM_L1_DATA_REQ;
		m.data_req.chan_nr = ((const struct l1ctl_info_ul *)p)->chan_nr;
		m.data_req.link_id = ((const struct l1ctl_info_ul *)p)->link_id;
		memcpy(m.data_req.block, p + sizeof(struct l1ctl_info_ul), GSM_L1_BLOCK_BYTES);
#ifdef SIEGSM_DEBUG
		if (!gsm_l1_traffic(m.data_req.chan_nr) && !(m.data_req.link_id & GSM_L1_LINK_SACCH))
			sdcch_trace("ul", 0, m.data_req.block);
		if (gsm_l1_traffic(m.data_req.chan_nr))
			printf("telephony: tch ul %s: %02x %02x %02x %02x %02x %02x\n",
			       m.data_req.link_id & GSM_L1_LINK_SACCH ? "sacch" : "facch", m.data_req.block[0],
			       m.data_req.block[1], m.data_req.block[2], m.data_req.block[3], m.data_req.block[4],
			       m.data_req.block[5]);
#endif
		break;
	case L1CTL_PARAM_REQ:
		/* After the uplink info header, as layer23's l1ctl_tx_param_req() puts it */
		if (n < sizeof(struct l1ctl_info_ul) + sizeof(struct l1ctl_par_req))
			return -EINVAL;
		if ((((const struct l1ctl_info_ul *)p)->chan_nr & 0xF8u) == CHAN_PDCH) {
			const struct l1ctl_par_req *order =
			        (const struct l1ctl_par_req *)(p + sizeof(struct l1ctl_info_ul));
			size_t extra = n - sizeof(struct l1ctl_info_ul) - sizeof(*order);
			bool power = extra == sizeof(struct osmo_l1ctl_packet_power);

			if (extra == sizeof(struct osmo_l1ctl_packet_assignment)) {
				struct osmo_l1ctl_packet_assignment a;

				memcpy(&a, order + 1, sizeof(a));
				return announce_assignment(&a);
			}
			if (extra == sizeof(param_start)) {
				memcpy(&param_start, order + 1, sizeof(param_start));
				return 0;
			}
			if (extra == sizeof(struct osmo_l1ctl_packet_ptcch))
				return packet_ptcch((const struct osmo_l1ctl_packet_ptcch *)(order + 1));
			return pdch_param(order, power ? (const struct osmo_l1ctl_packet_power *)(order + 1) : NULL);
		}
		p += sizeof(struct l1ctl_info_ul);
		m.type = GSM_L1_PARAM_REQ;
		m.param.timing_advance = ((const struct l1ctl_par_req *)p)->ta;
		m.param.tx_power = ((const struct l1ctl_par_req *)p)->tx_power;
		break;
	case L1CTL_CRYPTO_REQ: {
		/* After the uplink info header, as layer23's l1ctl_tx_crypto_req() puts it. Read
		 * from the header instead, the algorithm was the channel number (0x21 on the
		 * SDCCH/4) and the key empty, and no ciphered channel ever decoded. */
		if (n < sizeof(struct l1ctl_info_ul) + sizeof(struct l1ctl_crypto_req))
			return -EINVAL;
		p += sizeof(struct l1ctl_info_ul);
		const struct l1ctl_crypto_req *req = (const struct l1ctl_crypto_req *)p;

		if (n < sizeof(struct l1ctl_info_ul) + sizeof(*req) + req->key_len || req->key_len > GSM_L1_KEY_BYTES)
			return -EINVAL;
		m.type = GSM_L1_CRYPTO_REQ;
		m.crypto.chan_nr = dm_chan_nr;
		m.crypto.algo = req->algo;
		m.crypto.key_len = req->key_len;
		memcpy(m.crypto.key, req->key, req->key_len);
		break;
	}
	case L1CTL_NEIGH_PM_REQ: {
		const struct l1ctl_neigh_pm_req *req = (const struct l1ctl_neigh_pm_req *)p;

		if (n < sizeof(*req) || req->n > GSM_L1_NEIGH_LIST)
			return -EINVAL;
		/* The list replaces the old one, including when empty. */
		m.type = GSM_L1_NEIGH_PM_REQ;
		for (unsigned int i = 0; i < req->n; i++) {
			struct gsm_l1_channel c;

			if (req->tn[i] > 7)
				return -EINVAL;
			if (channel_of(ntohs(req->band_arfcn[i]), &c))
				m.neigh_pm_req.slots[m.neigh_pm_req.n++] = gsm_l1_neigh_slot(c, req->tn[i]);
		}
		return queue(&m);
	}
	case L1CTL_SIM_REQ: {
		uint8_t resp[MSG_MAX];
		int r;

		sims++;
		r = gsm_l1_sim(p, n, resp, sizeof(resp));

		int ret = r > 0 ? 0 : r;

		/* layer23 waits for ever for an answer without a status word: "technical problem". */
		if (r < 2) {
			resp[0] = 0x6f;
			resp[1] = 0x00;
			r = 2;
		}
		note_pin_tries(p, n, resp, r);
		chv_result(p, n, resp[r - 2], resp[r - 1]);
		toolkit_look();
		/* A command now would drop the response layer23 has yet to fetch. */
		if (resp[r - 2] != 0x9f && sim_take_pin_lost()) {
			ask_tries();
			osmo_l23_sim_pin_lost();
		}
		send_l23(L1CTL_SIM_CONF, 0, resp, (size_t)r);
		return ret;
	}
	case L1CTL_GPRS_UL_TBF_CFG_REQ:
	case L1CTL_GPRS_DL_TBF_CFG_REQ: {
		const struct l1ctl_gprs_dl_tbf_cfg_req *req = (const struct l1ctl_gprs_dl_tbf_cfg_req *)p;
		if (n < sizeof(*req))
			return -EINVAL;
		bool uplink = h->msg_type == L1CTL_GPRS_UL_TBF_CFG_REQ;
		struct osmo_l1ctl_usf usf;

		if (uplink && n == sizeof(*req) + sizeof(usf))
			memcpy(&usf, p + sizeof(*req), sizeof(usf));
		else if (n == sizeof(*req))
			memset(&usf, 0xff, sizeof(usf));
		else if (uplink)
			return -EINVAL;
		int rc = configure_tbf(uplink, req, &usf);

		if (rc)
			return rc;
		const struct packet_channel *asked = pdch_changes ? &pdch_next : &pdch;

		printf("telephony: gprs %s tbf tn %u ul=%02x dl=%02x start=%u\n", uplink ? "uplink" : "downlink",
		       asked->ul | asked->dl ? asked->tn : 0u, asked->ul, asked->dl, (unsigned)ntohl(req->start_fn));
		return 0;
	}
	case L1CTL_GPRS_UL_BLOCK_REQ: {
		const struct l1ctl_gprs_ul_block_req *req = (const struct l1ctl_gprs_ul_block_req *)p;

		size_t len = n - sizeof(*req);

		if (n <= sizeof(*req) || pdch.tn == GSM_L1_PDCH_NONE ||
		    (len > GSM_L1_PDCH_ACCESS_MAX && gsm_l1_pdch_coding(len) < 0))
			return -EINVAL;
		memset(&m, 0, sizeof(m));
		m.type = GSM_L1_PDCH_UL_REQ;
		/* A poll can still be due on the old control slot. */
		m.pdch_ul.tn = req->hdr.tn;
		m.pdch_ul.fn = ntohl(req->hdr.fn);
		m.pdch_ul.len = (uint8_t)len;
		memcpy(m.pdch_ul.block, req->data, m.pdch_ul.len);
		/* The console follows the packet traffic at a distance: a line per block would cost
		 * the stack its block pace (the console drains at the baud rate). */
		if (ul_blocks++ == 0 || (ul_blocks & 0x7u) == 0 ||
		    resource_request(m.pdch_ul.block, m.pdch_ul.len))
			printf("telephony: gprs ul block fn %u tn %u len %u: %02x %02x %02x %02x %02x\n", (unsigned)m.pdch_ul.fn,
			       m.pdch_ul.tn, m.pdch_ul.len, m.pdch_ul.block[0], m.pdch_ul.block[1], m.pdch_ul.block[2],
			       m.pdch_ul.block[3], m.pdch_ul.block[4]);
		break;
	}
	case L1CTL_TCH_MODE_REQ: {
		int rc;
		if (n < sizeof(struct l1ctl_tch_mode_req))
			return -EINVAL;
		m.type = GSM_L1_TCH_MODE_REQ;
		m.tch_mode = ((const struct l1ctl_tch_mode_req *)p)->tch_mode;
		if (!gsm_l1_channel_type(dm_chan_nr, m.tch_mode))
			return -ENOTSUP;
		rc = queue(&m);
		if (rc == 0)
			send_l23(L1CTL_TCH_MODE_CONF, 0, p, sizeof(struct l1ctl_tch_mode_conf));
		return rc;
	}
	case L1CTL_DM_FREQ_REQ: {
		const struct l1ctl_dm_freq_req *req;
		if (n < sizeof(struct l1ctl_info_ul) + sizeof(*req))
			return -EINVAL;
		req = (const struct l1ctl_dm_freq_req *)(p + sizeof(struct l1ctl_info_ul));
		m.type = GSM_L1_DM_FREQ_REQ;
		m.dm_freq.fn = ntohs(req->fn);
		m.dm_freq.tsc = req->tsc;
		if (!assignment_of(req->h, &req->h0, &req->h1, &m.dm_freq.assignment))
			return -EINVAL;
		break;
	}
	case L1CTL_TRAFFIC_REQ:
	case L1CTL_EXT_RACH_REQ:
		note_unsupported(h->msg_type);
		return -ENOTSUP;
	default:
		note_unsupported(h->msg_type);
		return -EINVAL;
	}
	return queue(&m);
}

/* ---- the worker ---- */

static volatile bool stopping; /* l1_stop() seen by the worker */
static atomic_bool switching; /* the worker turns the layer on or off (lock) */
static bool worker_runs;       /* from l1_start() to the worker's end (lock) */

#define DETACH_MS 5000u /* as T3220 (TS 24.008) and the EL71 stock (A0DA6E00) */
static atomic_uint detach_ms = DETACH_MS;

static uint32_t radio_ms(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint32_t)now.tv_sec * 1000u + now.tv_nsec / 1000000u;
}

static void radio_off(void) {
	struct l1ctl_reset res = {.type = reset_type};

	/* Keep the L1CTL transport running while MM establishes and releases RR.
	 * Never wait indefinitely for a network that has disappeared. */
	uint32_t start = radio_ms();
	osmo_l23_sim_suspend();
	while (!stopping && osmo_l23_sim_detaching() && radio_ms() - start < detach_ms)
		gsm_l1_work(50);
	if (osmo_l23_sim_detaching())
		printf("telephony: detach deadline reached\n");
	pthread_mutex_lock(&radio_lock);
	gsm_l1_stop();
	cbch_active = false;
	cbch_reset();
	radio_up = false;
	if (pm_parts > 0)
		pm_waiting = true;
	pm_parts = 0;
	/* Resets held for a search are confirmed: the layer is reset now. */
	for (unsigned int i = 0; reset_held && i < held_resets; i++)
		send_l23(L1CTL_RESET_CONF, 0, &res, sizeof(res));
	reset_held = false;
	held_resets = 0;
	packet_released();
	pthread_mutex_unlock(&radio_lock);
	siegsm_event_radio(false);
	printf("telephony: radio off\n");
	fflush(stdout);
}

static void radio_on(void) {
	int ret;

	pthread_mutex_lock(&radio_lock);
	ret = gsm_l1_start(on_ind, NULL);
	radio_up = ret == 0;
	if (radio_up && pm_waiting) {
		pm_waiting = false;
		pm_scan(pm_from, pm_to);
	} else if (radio_up) {
		(void)osmo_l1ctl_inproc_loss();
	}
	pthread_mutex_unlock(&radio_lock);
	if (radio_up) {
		osmo_l23_sim_resume();
		siegsm_event_radio(true);
	}
	printf("telephony: radio on %d\n", ret);
	if (ret == 0)
		print_subrange("start");
	fflush(stdout);
}

/* What a session leaves behind, for the next l1_start(). */
static void session_forget(void) {
	pthread_mutex_lock(&radio_lock);
	radio_up = false;
	cbch_active = false;
	cbch_reset();
	pm_waiting = false;
	pm_parts = 0;
	reset_held = false;
	held_resets = 0;
	packet_released();
	dm_chan_nr = 0;
	handed_over = false;
	pthread_mutex_unlock(&radio_lock);
	si_forget();
}

static void worker_end(void) {
	session_forget();
	pthread_mutex_lock(&lock);
	worker_runs = false;
	pthread_cond_broadcast(&ready);
	pthread_mutex_unlock(&lock);
}

static void *worker(void *arg) {
	/* GSM off (the user's setting): the layer is not started until it is turned on. */
	const bool on = radio_wanted;
	int ret = on ? gsm_l1_start(on_ind, NULL) : 0;

	(void)arg;
	radio_up = ret == 0 && on;
	if (radio_up)
		osmo_l23_sim_resume();
	pthread_mutex_lock(&lock);
	started = ret == 0 ? 1 : ret;
	pthread_cond_broadcast(&ready);
	pthread_mutex_unlock(&lock);
	printf(radio_up ? "telephony: l1 start %d\n" : "telephony: l1 start %d, radio off\n", ret);
	if (ret == 0 && radio_up)
		print_subrange("start");
	fflush(stdout);
	if (ret != 0) {
		worker_end();
		return NULL;
	}
	while (!stopping) {
		pthread_mutex_lock(&lock);
		switching = radio_wanted != radio_up;
		pthread_mutex_unlock(&lock);
		if (switching) {
			bool was_up = radio_up;

			if (radio_up)
				radio_off();
			else
				radio_on();
			if (!was_up && !radio_up) /* failed start */
				radio_wanted = radio_up;
			switching = false;
		} else if (radio_up) {
			gsm_l1_work(WORK_MS);
			/* The frame interrupt found out and can't tell the application, which starts the layer again. */
			if (l1hw_dsp_hung())
				siegsm_event_radio(true);
			subrange_watch();
			afc_track_watch();
		} else {
			usleep(WORK_MS * 1000);
		}
	}
	pthread_mutex_lock(&radio_lock);
	if (radio_up)
		gsm_l1_stop();
	radio_up = false;
	pthread_mutex_unlock(&radio_lock);
	printf("telephony: l1 stop\n");
	fflush(stdout);
	worker_end();
	return NULL;
}

bool l1_radio_wanted(void) {
	return radio_wanted && started >= 0 && worker_runs && !stopping;
}

void l1_radio_initial(bool on) {
	radio_wanted = on;
}

int l1_radio_set(bool on) {
	pthread_mutex_lock(&lock);
	int ret = started < 0 ? started : started && !stopping ? 0 : -ENOTCONN;
	if (!ret) {
		detach_ms = DETACH_MS;
		radio_wanted = on;
	}
	pthread_mutex_unlock(&lock);
	return ret;
}

static int radio_switch(bool on, uint32_t limit_ms) {
	int ret = l1_radio_set(on);

	if (ret != 0)
		return ret;
	for (unsigned int i = 0; i < limit_ms / 50u && (switching || radio_up != on); i++)
		usleep(50 * 1000);
	return !switching && radio_up == on ? 0 : -EIO;
}

int l1_radio(bool on) {
	/* The worker sees it within a work turn (WORK_MS). */
	return radio_switch(on, 3u * WORK_MS + (on ? 0u : DETACH_MS));
}

/* Also while the layer starts, at the phone's start or again: it goes off as soon as it is up. */
int l1_radio_off(uint32_t detach) {
	detach_ms = detach < DETACH_MS ? detach : DETACH_MS;
	pthread_mutex_lock(&lock);
	int ret = started < 0 ? started : worker_runs && !stopping ? 0 : -ENOTCONN;
	if (ret == 0)
		radio_wanted = false;
	pthread_mutex_unlock(&lock);
	if (ret != 0)
		return ret;
	/* A turn until the worker sees it, and one for the layer to stop. */
	for (unsigned int i = 0; i < (2u * WORK_MS + detach_ms) / 50u && (!started || switching || radio_up); i++)
		usleep(50 * 1000);
	return !started || switching || radio_up ? -EIO : 0;
}

bool l1_radio_on(void) {
	return started > 0 && !stopping && radio_up;
}

void l1_stop(void) {
	stopping = true;
}

#define L1_PRIORITY 120 /* above the UI (100) and the apps, as the stack's (telephony.c) */

int l1_start(void) {
	pthread_t tid;
	pthread_attr_t attr;
	struct sched_param sp = {.sched_priority = L1_PRIORITY};
	int ret;

	pthread_mutex_lock(&lock);
	if (worker_runs && !stopping && started >= 0) {
		pthread_mutex_unlock(&lock);
		return -EBUSY;
	}
	while (worker_runs)
		pthread_cond_wait(&ready, &lock);
	worker_runs = true;
	started = 0;
	stopping = false;
	pthread_mutex_unlock(&lock);
	osmo_l1ctl_inproc_set_bands(gsm_l1_band_mask());
	osmo_l1ctl_inproc_set_sink(from_l23, NULL);
	osmo_l1ctl_inproc_set_probe_sink(probe_from_l23);
	osmo_l1ctl_inproc_set_handover_sink(handover_from_l23);
	osmo_l1ctl_inproc_set_paging_sink(paging_from_l23);
	/* The worker carries layer 1's requests to the stack as they come: the stack answers them
	 * within ten frames, so the worker must not wait behind an app (traced: the browser's TLS
	 * handshake starved it, and every uplink block came late). */
	pthread_attr_init(&attr);
	if (pthread_attr_setschedparam(&attr, &sp) == 0 && pthread_attr_setschedpolicy(&attr, SCHED_FIFO) == 0)
		(void)pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
	ret = -pthread_create(&tid, &attr, worker, NULL);
	if (ret != 0) {
		pthread_attr_setinheritsched(&attr, PTHREAD_INHERIT_SCHED);
		ret = -pthread_create(&tid, &attr, worker, NULL);
	}
	pthread_attr_destroy(&attr);
	if (ret != 0) {
		pthread_mutex_lock(&lock);
		started = ret;
		worker_runs = false;
		pthread_cond_broadcast(&ready);
		pthread_mutex_unlock(&lock);
		return ret;
	}
	pthread_detach(tid);
	pthread_mutex_lock(&lock);
	while (started == 0)
		pthread_cond_wait(&ready, &lock);
	ret = started < 0 ? started : 0;
	pthread_mutex_unlock(&lock);
	return ret;
}

uint32_t l1_dropped(void) {
	return dropped;
}

void l1_brief(char *buf, size_t size) {
	snprintf(buf, size, "pm=%lu fbsb=%lu ccch_mode=%lu dm_est=%lu data_ind=%lu",
	         (unsigned long)reqs[GSM_L1_PM_REQ], (unsigned long)reqs[GSM_L1_FBSB_REQ],
	         (unsigned long)reqs[GSM_L1_CCCH_MODE_REQ], (unsigned long)reqs[GSM_L1_DM_EST_REQ],
	         (unsigned long)inds[GSM_L1_DATA_IND - GSM_L1_RESET_CONF]);
}

void l1_report_timing(void) {
	uint32_t frame, mid, commit;
	gsm_l1_late_counts(&frame, &mid, &commit);
	printf("telephony: timing late_frame=%lu late_mid=%lu late_commit=%lu\n",
	       (unsigned long)frame, (unsigned long)mid, (unsigned long)commit);
	if (mid) {
		uint16_t tick, scheduled;
		gsm_l1_first_late_mid(&tick, &scheduled);
		printf("telephony: first late INT1 tick=%u scheduled=%u\n", tick, scheduled);
	}
}

void l1_report(void) {
	static const char *const req_names[] = {"reset", "pm", "fbsb", "ccch_mode", "rach", "dm_est",
	                                        "dm_rel", "data", "param", "crypto", "neigh_pm"};
	static const char *const ind_names[] = {"reset", "pm", "fbsb", "rach", "data_conf", "data_ind",
	                                        "neigh_pm"};

	printf("telephony: l1 requests");
	for (unsigned int i = 0; i < sizeof(reqs) / sizeof(reqs[0]); i++)
		printf(" %s=%lu", req_names[i], (unsigned long)reqs[i]);
	printf(" sim=%lu sched_resets=%lu held_resyncs=%lu | indications", (unsigned long)sims,
	       (unsigned long)sched_resets, (unsigned long)held_resyncs);
	for (unsigned int i = 0; i < sizeof(inds) / sizeof(inds[0]); i++)
		printf(" %s=%lu", ind_names[i], (unsigned long)inds[i]);
	printf("\n");
	struct gsm_l1_rx_info rx;

	gsm_l1_rx_info(&rx);
	if (rx.cal == 0)
		printf("telephony: l1 rx calibration eelite afc=%04x cell gain=%04x rxlev=%u (camp uncalibrated)\n", rx.afc,
		       rx.cell_gain, rx.rxlev);
	else
		printf("telephony: l1 rx calibration %s %d block %u afc=%04x cell gain=%04x rxlev=%u (camp uncalibrated)\n",
		       rx.cal > 0 ? "none" : "nominal", rx.cal, rx.cal_block, rx.afc, rx.cell_gain, rx.rxlev);
	printf("telephony: l1 tx %s power=%u ta=%u\n", gsm_l1_transmit_on() ? "on" : "off", rx.tx_power,
	       rx.tx_ta);
	print_afc("l1", -1);
	struct gsm_l1_afc_track_info track;

	gsm_l1_afc_track(&track);
	print_track("now", &track);
	print_subrange("now");
	int c10 = rx.temp_dk - 2730;

	printf("telephony: l1 tx temperature=%d.%dK (%s%d.%dC) state=%u %s\n", rx.temp_dk / 10,
	       rx.temp_dk % 10, c10 < 0 ? "-" : "", abs(c10) / 10, abs(c10) % 10, rx.temp_state,
	       gsm_l1_temp_name(rx.temp_status));
#ifdef SIEGSM_DEBUG
	printf("telephony: cell blocks ccch=%lu bcch=%lu bad=%lu ia=%lu pages=%lu packet=%lu\n",
	       (unsigned long)ccch_blocks, (unsigned long)bcch_blocks, (unsigned long)cell_bad,
	       (unsigned long)ia_count, (unsigned long)pages, (unsigned long)packet_grants);
#endif
	struct gsm_l1_pdch_trace t;

	gsm_l1_pdch_trace(&t);
#ifdef SIEGSM_DEBUG
	printf("telephony: cell trace armed=%lu refused=%lu read=%lu lost=%lu rach=%lu on_rx=%lu blocked=%lu\n",
	       (unsigned long)t.cell_armed, (unsigned long)t.cell_refused, (unsigned long)t.cell_read,
	       (unsigned long)t.cell_lost, (unsigned long)t.rach_sent, (unsigned long)t.rach_on_rx,
	       (unsigned long)t.rach_blocked);
#endif
	if (pdch.tn != GSM_L1_PDCH_NONE || pdch_blocks) {
		printf("telephony: pdch tn %u ul=%u rach_fn=%lu armed=%lu read=%lu lost=%lu tx=%lu rts=%lu ul_req=%lu blocks=%lu "
		       "refused=%lu/%lu/%lu rejected=%lu tx_late=%lu tx_full=%lu preempted=%lu control=%lu dummy=%lu tx_busy=%lu@%lu tx_fail=%lu last fn=%lu+%lu status=%04x\n",
		       pdch.tn, t.uplink, (unsigned long)t.rach_fn, (unsigned long)t.armed,
		       (unsigned long)t.read, (unsigned long)t.lost, (unsigned long)t.tx, (unsigned long)t.rts,
		       (unsigned long)t.ul_req, (unsigned long)pdch_blocks, (unsigned long)t.arm_busy,
		       (unsigned long)t.arm_setup, (unsigned long)t.arm_refused, (unsigned long)t.rejected,
		       (unsigned long)t.tx_late, (unsigned long)t.tx_full, (unsigned long)t.tx_preempted,
		       (unsigned long)t.tx_control, (unsigned long)t.tx_dummy, (unsigned long)t.tx_busy, (unsigned long)t.tx_busy_fn,
		       (unsigned long)t.tx_fail, (unsigned long)t.last_fn, (unsigned long)t.read_offset,
		       t.last_status);
	}
}
