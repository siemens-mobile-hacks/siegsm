/* SPDX-License-Identifier: MIT */
#include <string.h>
#include <stdio.h>

#include "l1_internal.h"
#include <errno.h>
#include "fake_agc.h"
#include "fake_neighbour.h"
struct l1_sched_state l1;
static int writes, commands;
static uint8_t sent[2], control_header[2], control_block[GSM_L1_BLOCK_BYTES];
void l1_dsp_ul_block(const uint8_t block[GSM_L1_BLOCK_BYTES]) {
	memcpy(control_header, block, sizeof(control_header));
	memcpy(control_block, block, sizeof(control_block));
	if (writes < 2)
		sent[writes] = block[0];
	writes++;
}
int l1_dsp_cch_tx(unsigned int tsc, uint32_t fn) {
	(void)tsc;
	(void)fn;
	commands++;
	return 0;
}
static unsigned int indications, cells, reads;
static int16_t sample;
static uint8_t reported[64];

int16_t l1_dsp_camp_level(unsigned int region) {
	reads++;
	return region ? L1_LEVEL_NONE : sample;
}
uint8_t l1_rxlev_of(int16_t level) {
	return (uint8_t)level;
}

static unsigned int serving_levels;
static uint16_t serving_last;
void l1_afc_serving_level(uint16_t eighths) {
	serving_levels++;
	serving_last = eighths;
}

void l1_afc_tx_level(uint8_t pcl) {
	(void)pcl;
}

static unsigned confirmations;
static unsigned sacch_reads, sacch_skips, sacch_data, report_periods;
static uint32_t sacch_fn;
static unsigned sacch_crc;

void l1_dsp_modulator_band(unsigned int band) { (void)band; }
bool l1_dsp_setup_poll(void) { return true; }
void l1_dsp_rach_words(uint8_t ra, uint8_t bsic) {
	(void)ra;
	(void)bsic;
}
void l1_slots_monitor_at(unsigned int bank, struct gsm_l1_channel c, uint16_t state) {
	(void)bank;
	(void)c;
	(void)state;
}

uint16_t l1hw_dsp_shared_get(unsigned int word) {
	(void)word;
	return 0;
}

void l1hw_dsp_shared_set(unsigned int word, uint16_t value) {
	if (word == L1_W_TCH_DL_SACCH && value == 3)
		sacch_skips++;
}

int l1_dsp_tch_dl(uint8_t block[GSM_L1_BLOCK_BYTES], bool facch, uint16_t *errors) {
	if (facch)
		return 0;
	memset(block, 0, GSM_L1_BLOCK_BYTES);
	block[0] = sacch_reads ? 1 : 0xe9;
	block[1] = sacch_reads ? 2 : 0x91;
	block[2] = 0x0d; /* SAPI 3 */
	*errors = 7;
	return ++sacch_reads == 1 ? 1 : sacch_reads == 2 ? -1 : 0;
}

bool l1_handover_access(void) {
	return false;
}

bool l1_dsp_pending(void) {
	return false;
}

bool l1_pdch_moved(void) { return false; }
bool l1_pdch_busy(void) {
	return false;
}

static int drops;
bool l1_ring_put(struct l1_ring *r, const struct gsm_l1_msg *m) {
	if (r == &l1.ind && m->type == GSM_L1_DATA_CONF && m->data_conf.chan_nr == l1.dm_chan_nr)
		confirmations++;
	if (r == &l1.ind && m->type == GSM_L1_DATA_IND && m->data_ind.link_id == GSM_L1_LINK_SACCH) {
		sacch_data++;
		sacch_fn = m->data_ind.fn;
		sacch_crc = m->data_ind.fire_crc;
	}
	if (r == &l1.ind && m->type == GSM_L1_TCH_PERIOD_IND && m->tch_period_chan == l1.dm_chan_nr)
		report_periods++;
	if (r == &l1.ind && m->type == GSM_L1_NEIGH_PM_IND) {
		indications++;
		for (unsigned int i = 0; i < m->neigh_pm_ind.n; i++) {
			const struct gsm_l1_neigh *n = &m->neigh_pm_ind.cells[i];
			reported[n->c.arfcn - 512u] = n->rxlev;
			cells++;
		}
	}
	if (r == &l1.ind && m->type == GSM_L1_RACH_CONF && m->flags == GSM_L1_F_DROPPED &&
	    m->rach_conf.fn == 123)
		drops++;
	return true;
}

static int check_slot(bool eight, unsigned int sub, unsigned int dcch, unsigned int acch) {
	l1 = (struct l1_sched_state){.dm = true, .dsp_ready = true, .dm_sdcch8 = eight, .dm_sub = sub};
	l1.tx_dcch.pending = l1.tx_acch.pending = true;
	l1.tx_report = 9;
	l1.tx_level = 10;
	l1.dm_ta = 4;
	writes = commands = 0;
	for (l1.fn = 101; l1.fn < 202; l1.fn++) {
		l1_camp_frame_tx();
		if (l1.fn + 2 == 102 + acch && (control_header[0] != 9 || control_header[1] != 4))
			return 1;
		if (l1.tx_dcch.active != (l1.fn + 1 >= 102 + dcch) ||
		    l1.tx_acch.active != (l1.fn + 1 >= 102 + acch))
			return 1;
	}
	return writes != 3 || commands != 3; /* the channel's own comes twice */
}

static int check_burst(bool late) {
	l1 = (struct l1_sched_state){.dm = true, .dsp_ready = true, .dm_chan_nr = GSM_L1_CHAN_SDCCH4(0)};
	struct gsm_l1_msg m = {.type = GSM_L1_DATA_REQ, .data_req.chan_nr = l1.dm_chan_nr};
	writes = commands = 0;
	m.data_req.block[0] = 3; /* LAPDm RR */
	l1_queue_data(&m);
	l1.fn = 35;
	if (late)
		l1_camp_frame_tx(); /* first block already written to shared RAM */
	m.data_req.block[0] = 1; /* first I frame */
	l1_queue_data(&m);
	for (; l1.fn < 90; l1.fn++)
		l1_camp_frame_tx();
	return writes != 2 || commands != 2 || sent[0] != 3 || sent[1] != 1 ||
	       l1.tx_dcch.pending || l1.tx_dcch.queued;
}

/* The stocks leave no uplink block of a signalling channel empty:
 * fill frames, and the last measurement report on the SACCH. Not before layer 2's first block, and
 * without a confirmation. */
static int check_fill(void) {
	static const uint8_t report[] = {1, 3, 0x49, 6, 0x15, 42};
	l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .dm = true, .dsp_ready = true,
	                             .dm_sdcch8 = true, .dm_chan_nr = 0x40, .dm_ta = 3};
	struct gsm_l1_msg m = {.type = GSM_L1_DATA_REQ, .data_req.chan_nr = l1.dm_chan_nr};
	unsigned int blocks = 0, wrong = 0;

	confirmations = commands = 0;
	for (l1.fn = 0; l1.fn < 408; l1.fn++) {
		int before = commands;

		if (l1.fn == 90) {
			m.data_req.block[0] = 0x3f;
			l1_queue_data(&m);
			m.data_req.link_id = GSM_L1_LINK_SACCH;
			memcpy(m.data_req.block + 2, report, sizeof(report));
			l1_queue_data(&m);
		}
		l1_camp_frame_tx();
		l1_camp_frame_start();
		if (commands == before)
			continue;
		unsigned int t3 = (l1.fn + 1) % 51;
		if (++blocks == 1 && (t3 != 15 || control_block[0] != 0x3f))
			wrong++;
		if (blocks > 1 && t3 == 15 && (memcmp(control_block, (uint8_t[]){1, 3, 1, 0x2b}, 4) || control_block[22] != 0x2b))
			wrong++;
		if (t3 == 47 && (control_block[1] != 3 || memcmp(control_block + 2, report, sizeof(report))))
			wrong++;
	}
	/* From frame 102: six blocks of the channel and three of its SACCH, of which layer 2 sent one each. */
	if (wrong || blocks != 9 || confirmations != 2) {
		fprintf(stderr, "uplink fill: %u blocks, %u wrong, %u confirmed\n", blocks, wrong, confirmations);
		return 1;
	}
	/* A layer 3 without a report for 20 periods is dead: silence, until it comes back. */
	for (; l1.fn < 90 + 23 * 102; l1.fn++) {
		l1_camp_frame_tx();
		l1_camp_frame_start();
	}
	int before = commands;
	for (; l1.fn < 90 + 26 * 102; l1.fn++) {
		l1_camp_frame_tx();
		l1_camp_frame_start();
	}
	const bool silent = commands == before && l1_layer3_dead(); /* and no window (l1_tx_window()) */
	l1_queue_data(&m);
	if (l1_layer3_dead())
		return 1;
	for (; l1.fn < 90 + 29 * 102; l1.fn++) {
		l1_camp_frame_tx();
		l1_camp_frame_start();
	}
	if (!silent || commands - before != 9 || before < 9 + 2 * 18) {
		fprintf(stderr, "uplink fill: %d blocks before, silent %d, %d after\n", before, silent, commands - before);
		return 1;
	}
	return 0;
}

/* A traffic channel sends in every frame, also with a layer 3 that died before its first report. */
static int check_dead_layer3(void) {
	l1 = (struct l1_sched_state){.dm = true};
	for (unsigned int i = 0; i < 19; i++)
		l1_fill_uplink(&l1.tx_acch);
	if (l1_layer3_dead())
		return 1;
	l1_fill_uplink(&l1.tx_acch);
	const bool dead = l1_layer3_dead();
	l1.dm = false;
	return !dead || l1_layer3_dead() || l1.tx_acch.pending;
}

/* The DSP's clock comes on a frame ahead of an access burst. */
static int check_rach_clock(void) {
	l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .fn = 20, .rach_pending = true, .rach_fn = 21,
	                             .dsp_ready = true, .dsp_off = true, .pdch_tn = GSM_L1_PDCH_NONE};
	l1_camp_frame_start();
	if (l1.tx_kind != L1_TX_NONE || !l1.rach_pending)
		return 1;
	l1.dsp_off = false;
	l1.fn++;
	l1_camp_frame_start();
	return l1.tx_kind != L1_TX_RACH || l1.rach_pending;
}

/* A block queued in the middle of its four frames waits for the next one: the DSP sends four bursts
 * from the frame it gets the command in. */
static int check_late_block(void) {
	const unsigned start = 15; /* SDCCH/8 subchannel 0 */

	for (unsigned late = 0; late < 5; late++) {
		l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .dm = true,
		        .dsp_ready = true, .dm_sdcch8 = true, .dm_chan_nr = 0x40,
		        .fn = 51 * 3 + start - 1 + late};
		struct gsm_l1_msg m = {.type = GSM_L1_DATA_REQ, .data_req.chan_nr = l1.dm_chan_nr};
		uint32_t first = 0;
		unsigned windows = 0;
		commands = 0;
		l1_queue_data(&m);
		for (unsigned i = 0; i < 60; i++, l1.fn++) {
			l1_camp_frame_tx();
			l1_camp_frame_start();
			if (l1.tx_kind == L1_TX_BLOCK && !windows++)
				first = l1.fn + 1;
		}
		if (!commands || commands > 2 || windows != 4u * (unsigned)commands || first % 51 != start) {
			fprintf(stderr, "block queued %u frames late: %u windows from T3 %u\n", late, windows, first % 51);
			return 1;
		}
	}
	return 0;
}

static uint8_t sacch_header[4];
static unsigned sacch_writes, facch_writes, requests, fills;

void l1_dsp_tch_ul(const uint8_t block[GSM_L1_BLOCK_BYTES], unsigned base) {
	if (base == L1_W_TCH_UL_FACCH) {
		facch_writes++;
		if (block[0] == 1 && block[1] == 3 && block[2] == 1) {
			for (unsigned i = 3; i < GSM_L1_BLOCK_BYTES; i++)
				if (block[i] != 0x2b)
					return;
			fills++;
		}
	}
	if (base == L1_W_TCH_UL_SACCH) {
		memcpy(sacch_header, block, sizeof(sacch_header));
		sacch_writes++;
	}
}

void l1_dsp_tch_facch_go(void) {
	requests++;
}

static void send_sacch(uint32_t fn, uint8_t level, uint8_t ta) {
	l1.fn = fn;
	l1.tx_report = level;
	l1.tx_level = level + 1;
	l1.dm_ta = ta;
	l1.tx_acch.active = false;
	uplink_tch();
}

/* LAPDm can ask for SAPI 3 between a report and its SACCH opportunity. */
static int check_sacch_signalling(void) {
	l1 = (struct l1_sched_state){.dm = true, .dm_tch = true, .dm_chan_nr = GSM_L1_CHAN_TCHF};
	struct gsm_l1_msg m = {.type = GSM_L1_DATA_REQ, .data_req.chan_nr = l1.dm_chan_nr,
	                       .data_req.link_id = GSM_L1_LINK_SACCH};
	memcpy(m.data_req.block + 2, (uint8_t[]){1, 3, 0x49, 6, 0x15}, 5);
	l1_queue_data(&m);
	m.data_req.block[7] = 42;
	l1_queue_data(&m);
	if (l1.tx_acch.queued || l1.tx_acch.block[7] != 42)
		return 1;
	l1.tx_acch.written = true;
	m.data_req.block[7] = 43;
	l1_queue_data(&m);
	if (!l1.tx_acch.queued || l1.tx_acch.block[7] != 42 || l1.tx_acch.next[7] != 43)
		return 1;
	l1.tx_acch.written = false;
	m.data_req.link_id |= 3;
	m.data_req.block[2] = 0x0d;
	m.data_req.block[3] = 0x3f; /* SAPI 3 SABM */
	l1_queue_data(&m);
	if (l1.tx_acch.block[2] != 1 || l1.tx_dcch.pending)
		return 1;
	l1.dm_carrier.band = GSM_L1_BAND_DCS1800;
	sacch_writes = 0;
	send_sacch(9, 5, 10);
	if (sacch_writes)
		return 1;
	send_sacch(10, 7, 11);
	if (sacch_writes != 1 || !l1.tx_acch.pending ||
	    memcmp(sacch_header, (uint8_t[]){7, 11, 1, 3}, sizeof(sacch_header)))
		return 1;
	send_sacch(114, 9, 12);
	return sacch_writes != 2 || l1.tx_acch.pending ||
	       memcmp(sacch_header, (uint8_t[]){9, 12, 0x0d, 0x3f}, sizeof(sacch_header));
}

/* A0BAE4AC acknowledges a partial period without consuming stale headers. */
static int check_sacch_result(void) {
	for (unsigned tn = 0; tn < 8; tn++) {
		for (unsigned mode = 0; mode < 3; mode++) {
			uint8_t nr = (mode ? GSM_L1_CHAN_TCHH(mode - 1) : GSM_L1_CHAN_TCHF) | tn;
			unsigned phase = mode ? (tn & 6u) + mode - 1 : tn;
			uint32_t fourth = GSM_L1_HYPERFRAME - 104 + 13 * phase + 90;
			l1 = (struct l1_sched_state){.dm = true, .dm_tch = true, .dm_tn = tn, .dm_chan_nr = nr};
			l1.tx_acch.pending = true;
			sacch_reads = sacch_skips = sacch_data = report_periods = 0;
			for (l1.fn = fourth - 1; l1.fn <= fourth + 327; l1.fn++) {
				uplink_tch();
				l1_tch_downlink();
				unsigned complete = (l1.fn >= fourth + 104) + (l1.fn >= fourth + 208) + (l1.fn >= fourth + 312);
				unsigned reports = (l1.fn >= fourth + 118) + (l1.fn >= fourth + 222) + (l1.fn >= fourth + 326);
				if (report_periods != reports || sacch_skips != (unsigned)(l1.fn >= fourth) + (complete == 3) || sacch_reads != complete ||
				    sacch_data != complete || (complete && sacch_fn != fourth + 104 * complete) ||
				    (complete && (l1.dm_power != 9 || l1.ta_order != 17)) ||
				    (complete && sacch_crc != (complete == 1 ? GSM_L1_CRC_OK : GSM_L1_CRC_BAD))) {
					fprintf(stderr, "SACCH TN%u mode %u frame %u\n", tn, mode, l1.fn);
					return 1;
				}
			}
		}
	}
	return 0;
}

static int check_facch_order(void) {
	l1 = (struct l1_sched_state){.dm = true, .dm_tch = true, .dm_chan_nr = GSM_L1_CHAN_TCHF,
	                            .tch_phase = 1, .fn = 1};
	struct gsm_l1_msg m = {.type = GSM_L1_DATA_REQ, .data_req.chan_nr = l1.dm_chan_nr};
	l1_queue_data(&m);
	l1_queue_data(&m);
	fills = confirmations = requests = 0;
	l1_camp_frame_tx();
	l1.tch_phase = 2;
	l1.tch_restart = true;
	l1_camp_frame_tx();
	if (requests || confirmations || !l1.tx_dcch.queued)
		return 1;
	l1.tch_restart = false;
	for (; l1.fn <= 20; l1.fn++) {
		l1_camp_frame_tx();
		if (requests != 1u + (l1.fn >= 10) ||
		    confirmations != (unsigned)(l1.fn >= 10) + (l1.fn >= 19))
			return 1;
	}
	return fills != 3 || l1.tx_dcch.pending || l1.tx_dcch.active || l1.tx_dcch.queued;
}

/* half1-a/half4-a: the first report after the 7 to 8 order still carries 7. */
static int check_report_snapshot(void) {
	for (unsigned sub = 0; sub < 2; sub++) {
		l1 = (struct l1_sched_state){.dm = true, .dm_tch = true, .dm_tn = 2,
		        .dm_chan_nr = GSM_L1_CHAN_TCHH(sub) | 2, .dm_power = 7};
		l1.dm_carrier.band = GSM_L1_BAND_DCS1800;
		l1_tx_dm_start();
		l1_tx_param(8, 0);
		sacch_writes = 0;
		unsigned first = 36 + 13 * sub;
		for (l1.fn = first - 23; l1.fn <= first + 104; l1.fn++) {
			l1_tx_frame(l1.fn);
			if (l1.fn == first || l1.fn == first + 104) {
				l1.tx_acch.active = false;
				l1.tx_acch.pending = true;
				uplink_tch();
				if (sacch_writes != 1u + (l1.fn != first) ||
				    sacch_header[0] != 7u + (l1.fn != first)) {
					fprintf(stderr, "HR%u report FN %u PCL %u\n", sub, l1.fn, sacch_header[0]);
					return 1;
				}
			}
		}
	}
	return 0;
}

static int check_facch(void) {
	l1 = (struct l1_sched_state){.dm = true, .dm_tch = true, .dm_chan_nr = GSM_L1_CHAN_TCHF};
	struct gsm_l1_msg m = {.type = GSM_L1_DATA_REQ, .data_req.chan_nr = l1.dm_chan_nr};
	m.data_req.block[0] = 3;
	l1_queue_data(&m);
	m.data_req.block[0] = 1;
	l1_queue_data(&m);
	if (l1.tx_dcch.block[0] != 3)
		return 1;
	l1_block_started(&l1.tx_dcch, 18);
	if (!l1.tx_dcch.pending || l1.tx_dcch.block[0] != 1 || l1.tx_dcch.last_fn != 18)
		return 1;
	l1_block_started(&l1.tx_dcch, 27);
	return l1.tx_dcch.pending || l1.tx_dcch.queued;
}

/* The stock's frame after the SCH, moved by the equaliser's position from the strobe's (A0A6BC22). */
static int check_sync_rules(void) {
	int errors = 0;

	errors += l1_after_sch_ticks(9999 - 0x1ADB + 0x256) != 19999;
	errors += l1_after_sch_ticks(-9999 - 0x1ADB + 0x256) != 10001;
	errors += l1_after_sch_ticks(-1 - 0x1ADB + 0x256) != 19999;
	errors += l1_after_sch_ticks(0 - 0x1ADB + 0x256) != 10000;
	errors += l1_after_sch_ticks(-10000 - 0x1ADB + 0x256) != 16266;
	errors += l1_after_sch_ticks(10000 - 0x1ADB + 0x256) != 16266;
	errors += l1_after_sch_ticks(INT16_MIN) != 16266;
	errors += l1_after_sch_ticks(INT16_MAX) != 16266;
	errors += l1_after_sch_ticks(-11) != 16266; /* T-EL71-IDLE's position */
	errors += l1_after_sch_ticks(0x256) != 10000u + 0x1ADB; /* on the strobe: no shift */
	errors += l1_after_sch_ticks(0x257) - l1_after_sch_ticks(0x256) != 1;
	errors += l1_after_sch_ticks(-11) - l1_after_sch_ticks(-60) != 49;
	return errors;
}

/* A request queued since the last frame interrupt keeps the next ones coming. */
static int check_sleep_request(void) {
	struct gsm_l1_msg slots[4];

	l1 = (struct l1_sched_state){.mode = L1_MODE_CAMP, .have_fn = true, .fn = 1000,
	        .ccch_mode = GSM_L1_CCCH_COMBINED, .cbch_period = 9, .cbch_combined = 1,
	        .si3_period = 9, .si3_combined = 1, .pdch_tn = GSM_L1_PDCH_NONE,
	        .tx_kind = L1_TX_NONE, .drx_win_empty = true, .drx_win_fn = 1001,
	        .drx_bcch_fn = 1000, .req = {.slot = slots, .size = 4}};
	if (!gsm_l1_sleep_frames())
		return 1;
	l1.req.head = 1;
	if (gsm_l1_sleep_frames())
		return 1;
	l1.req.tail = 1;
	return !gsm_l1_sleep_frames();
}

static int check_rach_slots(void) {
	int errors = 0;
	for (unsigned int fn = 0; fn < 102; fn++) {
		unsigned int t3 = fn % 51;
		bool reserved = t3 < 4 || (t3 >= 6 && t3 <= 13) ||
		                (t3 >= 37 && t3 <= 44) || t3 >= 47;
		l1.ccch_mode = GSM_L1_CCCH_COMBINED;
		errors += l1_rach_frame_ok(fn) == reserved;
		l1.ccch_mode = GSM_L1_CCCH_NON_COMBINED;
		errors += !l1_rach_frame_ok(fn);
	}
	return errors;
}

static int check_neighbours(void) {
	struct gsm_l1_msg m = {.type = GSM_L1_NEIGH_PM_REQ, .neigh_pm_req.n = 64};
	l1 = (struct l1_sched_state){.nb_n = 1, .nb_at = 9};
	l1.nb[0].count = 2;
	l1.hist[0].serving = true;
	l1.hist[1].neighbours = l1.hist[2].neighbours = true;
	for (unsigned int i = 0; i < 64; i++) {
		struct gsm_l1_channel c = {.band = i % 4, .arfcn = 1023 - i};
		m.neigh_pm_req.slots[i] = gsm_l1_neigh_slot(c, i % 8);
	}
	l1_set_neighbours(&m);
	if (l1.nb_n != 64 || l1.nb_at || l1.nb[0].count || !l1.hist[0].serving ||
	    l1.hist[1].neighbours || l1.hist[2].neighbours)
		return 1;
	for (unsigned int i = 0; i < 64; i++)
		if (l1.nb[i].c.band != i % 4 || l1.nb[i].c.arfcn != 1023 - i || l1.nb[i].tn != i % 8)
			return 1;
	m.neigh_pm_req.n = 65;
	l1_set_neighbours(&m);
	if (l1.nb_n != 64)
		return 1;
	m.neigh_pm_req.n = 0;
	l1_set_neighbours(&m);
	return l1.nb_n != 0;
}

static int check_power_period(unsigned mode, unsigned tn) {
	static const uint8_t steps[][9] = {
		{13, 26, 36, 50, 64, 77, 91, 101},
		{11, 26, 38, 50, 65, 77, 89, 101},
		{0, 13, 26, 39, 52, 65, 78, 91},
		{0, 13, 25, 39, 51, 65, 77, 91, 103},
		{13, 25, 39, 51, 65, 77, 91, 103},
	};
	static const unsigned prepare[] = {35, 10, 103, 103, 12};
	bool traffic = mode >= 2;
	unsigned period = traffic ? 104 : 102;
	unsigned phase = traffic ? 13 * (mode == 2 ? tn : tn & 6u) : 0;
	unsigned reporting = traffic ? 13 * (mode == 2 ? tn : (tn & 6u) + mode - 3) :
	                               mode == 1 ? 12 : 37;
	uint8_t nr = mode >= 3 ? GSM_L1_CHAN_TCHH(mode - 3) : traffic ? GSM_L1_CHAN_TCHF : 0x20;
	l1 = (struct l1_sched_state){.dm_tch = traffic, .dm_sdcch8 = mode == 1,
	        .dm_sub = tn, .dm_tn = tn, .dm_chan_nr = nr | tn};
	l1.dm_carrier.band = GSM_L1_BAND_DCS1800;
	l1_tx_param(2, 3);
	l1.dm = true;
	l1_tx_dm_start();
	l1_tx_param(0xee, 0xc0);
	unsigned expected = 2;
	uint32_t start = GSM_L1_HYPERFRAME + phase + prepare[mode];
	for (uint32_t fn = start - period + 1; fn < start + period; fn++) {
		if (fn == start + 2)
			l1_tx_param(1, 0xff); /* no new TA, next target only */
		l1_tx_frame(fn);
		unsigned f = (fn - phase) % period;
		for (unsigned i = 0; i < (mode == 3 ? 9u : 8u); i++)
			if (fn >= start && f == steps[mode][i])
				expected++;
		if (l1.tx_level != expected || l1.tx_report != 2 ||
		    l1.dm_ta != (fn < start ? 3 : 63) ||
		    l1_report_period_start(fn) != (fn % period == reporting)) {
			fprintf(stderr, "power mode %u TN%u frame %u level %u expected %u\n",
			        mode, tn, fn, l1.tx_level, expected);
			return 1;
		}
	}
	l1_tx_frame(start + period);
	if (l1.tx_report != expected || l1.tx_target != 1 || l1.dm_ta != 63)
		return 1;
	l1_tx_dm_start();
	return l1.tx_level != 1 || l1.tx_report != 1;
}

static int check_half_monitor(void) {
	struct gsm_l1_msg m = {.type = GSM_L1_NEIGH_PM_REQ, .neigh_pm_req.n = 1};
	m.neigh_pm_req.slots[0] = 512;
	for (unsigned tn = 0; tn < 8; tn++) {
		for (unsigned sub = 0; sub < 2; sub++) {
			l1 = (struct l1_sched_state){.dm = true, .dm_tch = true, .dm_tn = tn,
			                             .dm_chan_nr = GSM_L1_CHAN_TCHH(sub) | tn,
			                             .dm_carrier.arfcn = 99};
			l1_set_neighbours(&m);
			for (unsigned fn = 0; fn < 106; fn++) {
				unsigned previous = reads;
				unsigned pos = fn % 26;
				l1.fn = l1.frames = fn;
				l1_collect_monitor();
				bool collect = sub ? pos != 13 && pos != 14 : pos != 25 && pos != 0;
				if (reads != previous + (fn >= 2 && collect))
					return 1;
				if (fn < 104) {
					bool prepare = sub ? pos != 11 && pos != 12 : pos != 23 && pos != 24;
					if (l1_dedicated_monitor(false).arfcn != (prepare ? 512 : 99)) {
						fprintf(stderr, "HR monitor TN%u sub%u frame %u\n", tn, sub, fn);
						return 1;
					}
				}
			}
		}
	}
	return 0;
}

static int check_dedicated_monitor(void) {
	struct gsm_l1_msg m = {.type = GSM_L1_NEIGH_PM_REQ, .neigh_pm_req.n = 32};
	l1 = (struct l1_sched_state){.dm = true, .dm_carrier.arfcn = 99};
	for (unsigned i = 0; i < 32; i++)
		m.neigh_pm_req.slots[i] = 512 + i;
	for (unsigned mode = 0; mode < 3; mode++) {
		l1.dm_tch = mode == 2;
		l1.dm_sdcch8 = mode == 1;
		for (unsigned sub = 0; sub < (mode ? 8u : 4u); sub++) {
			l1.dm_tn = l1.dm_sub = sub;
			l1_set_neighbours(&m);
			unsigned scheduled = 0;
			for (l1.fn = 0; l1.fn < (mode == 2 ? 104u : 102u); l1.fn++) {
				if (l1_dedicated_monitor(true).arfcn != 99)
					return 1;
				if (l1_dedicated_monitor(false).arfcn != 99)
					scheduled++;
			}
			if (scheduled != (mode == 2 ? 96u : 87u))
				return 1;
		}
	}
	l1.dm_tn = 0;
	l1_set_neighbours(&m);
	l1.frames = UINT32_MAX - 1u;
	l1.fn = 0;
	if (l1_dedicated_monitor(false).arfcn != 512)
		return 1;
	l1.frames++;
	l1_collect_monitor();
	if (reads)
		return 1;
	l1.frames++;
	sample = 42;
	l1_collect_monitor();
	l1_collect_monitor();
	if (reads != 1 || reported[0] != 42 || cells != 1)
		return 1;
	l1_dedicated_monitor(false);
	l1_set_neighbours(&m);
	l1.frames += 2;
	l1_collect_monitor();
	if (reads != 1)
		return 1;
	indications = cells = 0;
	for (l1.fn = 1; l1.fn <= 104; l1.fn++) {
		l1.frames++;
		sample = l1.fn == 3 ? L1_LEVEL_NONE : 35;
		l1_collect_monitor();
		if (l1.fn < 103)
			l1_dedicated_monitor(false);
	}
	if (indications != 3 || cells != 32)
		return 1;
	for (unsigned i = 0; i < 32; i++)
		if (reported[i] != 35 || l1.nb[i].count)
			return 1;
	l1_clear_neighbours();
	return l1_dedicated_monitor(false).arfcn != 99;
}

/* FW89 doc/hw/gsm-l1.md fact 30: a round of 204 frames takes min(BA, 6) neighbours, three a
 * frame, then the serving cell, whose level a neighbour slot reports like the serving monitor. */
static int check_monitor_round(void) {
	static const unsigned int want[][4] = {{10, 3, 3, 0}, {6, 3, 3, 0}, {4, 3, 1, 0}, {1, 1, 0, 0}};
	struct gsm_l1_msg m = {.type = GSM_L1_NEIGH_PM_REQ};

	for (unsigned int t = 0; t < sizeof(want) / sizeof(want[0]); t++) {
		l1 = (struct l1_sched_state){.frames = UINT32_MAX - 100u};
		m.neigh_pm_req.n = (uint8_t)want[t][0];
		for (unsigned int i = 0; i < m.neigh_pm_req.n; i++)
			m.neigh_pm_req.slots[i] = (uint16_t)(512u + i);
		l1_set_neighbours(&m);
		for (unsigned int round = 0; round < 3; round++) {
			for (unsigned int k = 1; k < 4; k++) {
				if (l1_nb_round_take() != want[t][k]) {
					fprintf(stderr, "round %u of %u neighbours: take %u\n", round, want[t][0], k);
					return 1;
				}
				l1.frames++;
			}
			while (l1.frames + 3u - (UINT32_MAX - 100u) < 204u * (round + 1u)) {
				if (l1_nb_round_take())
					return 1;
				l1.frames++;
			}
			l1.frames += 3u;
		}
	}
	struct l1_mon_hist h = {.neighbours = true, .nb_slots = {0, L1_NB_SERVING, L1_NB_SERVING}};
	unsigned int reads_before = reads;
	int16_t sample_before = sample;
	l1.frames = 0;
	sample = 30;
	serving_levels = 0;
	indications = cells = 0;
	l1_read_monitors(&h);
	if (serving_levels || l1.nb[0].count != 1 || l1.rxlev)
		return 1;
	l1.frames = 1; /* the other bank: region 4, the fake's L1_LEVEL_NONE for every slot */
	l1_read_monitors(&h);
	h.nb_slots[0] = L1_NB_SERVING;
	l1.frames = 0;
	l1_read_monitors(&h);
	int bad = serving_levels != 1 || serving_last != 60 || l1.rxlev != 30 || l1.nb[0].count != 1 ||
	          cells;
	reads = reads_before; /* the later checks count their own reads */
	sample = sample_before;
	return bad;
}

/* EL71 preparation schedules A0C804F2, A0C80692 and A0C80832. */
static int check_facch_schedule(void) {
	for (unsigned tn = 0; tn < 8; tn++) {
		for (unsigned mode = 0; mode < 3; mode++) {
			uint8_t nr = (mode ? GSM_L1_CHAN_TCHH(mode - 1) : GSM_L1_CHAN_TCHF) | tn;
			for (uint32_t fn = GSM_L1_HYPERFRAME - 52; fn < GSM_L1_HYPERFRAME + 52; fn++) {
				l1 = (struct l1_sched_state){.dm = true, .dm_tch = true, .dm_chan_nr = nr,
				                             .dm_tn = tn, .fn = fn};
				l1.tx_dcch.pending = true;
				facch_writes = requests = 0;
				unsigned pos = fn % 26;
				bool due = pos == 5 || pos == 14 || pos == 23 ||
				           (!mode && (pos == 1 || pos == 10 || pos == 18));
				uplink_tch();
				/* A scheduled block has exactly one frame-start submission. */
				if (facch_writes != due || requests != due || l1.tx_dcch.active != due ||
				    l1.tx_dcch.pending == due) {
					fprintf(stderr, "FACCH TN%u mode %u frame %u\n", tn, mode, fn);
					return 1;
				}
				/* A silent opportunity still refreshes the DSP buffer.
				 * An outstanding block keeps its own confirmation. */
				fills = 0;
				l1.tx_dcch.pending = false;
				uplink_tch();
				if (fills != due || requests != due || l1.tx_dcch.active != due)
					return 1;
				if (!due)
					continue;
				if (!mode) {
					if (l1.tx_dcch.last_fn != fn + 9)
						return 1;
					continue;
				}
				unsigned n = 0;
				for (uint32_t f = fn + 1; f < l1.tx_dcch.last_fn; f++)
					n += f % 13 != 12 && l1_tch_burst(f, nr);
				if (n != 6 || l1.tx_dcch.last_fn > fn + 14)
					return 1;
			}
		}
	}
	return 0;
}

int main(void) {
	int errors = check_burst(false) + check_burst(true) + check_facch() + check_sync_rules();
	errors += check_late_block();
	errors += check_fill();
	errors += check_dead_layer3();
	errors += check_rach_clock();
	errors += check_sacch_signalling();
	errors += check_sacch_result();
	errors += check_report_snapshot();
	errors += check_facch_order();
	errors += check_neighbours();
	errors += check_monitor_round();
	errors += check_facch_schedule();
	l1 = (struct l1_sched_state){.cbch_enabled = true, .cbch_tn = 1,
	                             .ccch_mode = GSM_L1_CCCH_COMBINED, .pdch_tn = GSM_L1_PDCH_NONE};
	errors += l1_cbch_can_preempt(&l1, 6);
	l1.cbch_period = l1.si3_period = 3;
	l1.cbch_combined = l1.si3_combined = 1;
	l1.cbch_protected_mf = 2;
	for (unsigned frame = 6; frame < 51 * 18; frame += 51) {
		bool available = (frame / 51) % 3 != 1;
		errors += l1_cbch_can_preempt(&l1, frame) != available;
		errors += l1_cbch_can_preempt(&l1, GSM_L1_HYPERFRAME + frame) != available;
	}
	l1.si3_period = 4;
	errors += l1_cbch_can_preempt(&l1, 6);
	l1.si3_period = 3;
	l1.si3_combined = 0;
	errors += l1_cbch_can_preempt(&l1, 6);
	l1.cbch_reserved = true;
	errors += !l1_cbch_can_preempt(&l1, 6);
	l1.grant_wait = 1;
	errors += l1_cbch_can_preempt(&l1, 6);
	l1.grant_wait = 0;
	l1.rach_pending = true;
	errors += l1_cbch_can_preempt(&l1, 6);
	l1.rach_pending = false;
	l1.pdch_tn = 7;
	errors += l1_cbch_can_preempt(&l1, 6);
	l1.pdch_tn = GSM_L1_PDCH_NONE;
	l1.dm = true;
	errors += l1_cbch_can_preempt(&l1, 6);
	errors += check_dedicated_monitor();
	errors += check_half_monitor();
	errors += !l1_cbch_skipped(408 + 8, 8, 2);
	errors += !l1_cbch_skipped(816 + 161, 8, 2);
	errors += l1_cbch_skipped(1224 + 8, 8, 2);
	errors += l1_cbch_skipped(32, 440, 14);
	for (unsigned fn = 0; fn < 816; fn++) {
		unsigned t = fn % 408;
		errors += l1_cbch_skipped(fn, 32, 0) != (fn >= 51 && fn < 408);
		errors += l1_cbch_skipped(fn, 59, 0) != (fn >= 102 && fn < 408);
		errors += l1_cbch_skipped(fn, 0, 0);
		bool expected = (t >= 32 && t <= 35) || (t >= 83 && t <= 86) ||
		                (t >= 134 && t <= 137) || (t >= 185 && t <= 188);
		errors += l1_cbch_frame(fn, 32) != expected;
		errors += l1_cbch_frame(fn, 8) != (t < 204 && t % 51 >= 8 && t % 51 <= 11);
	}
	for (unsigned mode = 0; mode < 5; mode++)
		for (unsigned tn = 0; tn < (mode == 0 ? 4u : 8u); tn++)
			errors += check_power_period(mode, tn);
	errors += check_rach_slots();
	errors += check_sleep_request();
	errors += !l1_high_band(GSM_L1_BAND_DCS1800) || !l1_high_band(GSM_L1_BAND_PCS1900) ||
	          l1_high_band(GSM_L1_BAND_GSM900) || l1_high_band(GSM_L1_BAND_GSM850);
	for (int traffic = 0; traffic < 2; traffic++) {
		l1 = (struct l1_sched_state){
		        .dm = true, .dsp_ready = true, .dm_tch = traffic, .dm_sub = 2, .dm_tn = 2};
		l1.tx_acch.pending = true;
		writes = commands = 0;
		for (l1.fn = 4; l1.fn <= 5; l1.fn++)
			l1_camp_frame_tx();
		printf("traffic=%d writes=%d CCH_TX=%d pending=%d active=%d\n", traffic, writes, commands,
		       l1.tx_acch.pending, l1.tx_acch.active);
		errors += writes != !traffic || commands != !traffic || l1.tx_acch.pending != traffic ||
		          l1.tx_acch.active != !traffic;
	}
	/* TS 45.002: uplink positions in the 51/102 frame cycles. */
	static const unsigned int dcch4[] = {37, 41, 47, 0};
	static const unsigned int acch4[] = {57, 61, 6, 10};
	static const unsigned int dcch8[] = {15, 19, 23, 27, 31, 35, 39, 43};
	static const unsigned int acch8[] = {47, 51, 55, 59, 98, 0, 4, 8};

	for (unsigned int i = 0; i < 4; i++)
		errors += check_slot(false, i, dcch4[i], acch4[i]);
	for (unsigned int i = 0; i < 8; i++)
		errors += check_slot(true, i, dcch8[i], acch8[i]);
	errors += GSM_L1_CHAN_SDCCH4(3) != 0x38 || GSM_L1_CHAN_SDCCH8(7) != 0x78;
	l1.rach_pending = true;
	l1.rach_fn = 123;
	l1_cancel_rach();
	l1_cancel_rach();
	errors += l1.rach_pending || drops != 1;
	return errors;
}
