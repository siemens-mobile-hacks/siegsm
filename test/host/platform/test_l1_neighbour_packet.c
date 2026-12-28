/* SPDX-License-Identifier: MIT */
/* Neighbour cells identified in the idle frame 25 of a packet channel (l1_neighbour.c, l1_pdch.c), which
 * the interference measurement has when the search leaves it. */
#define PACKET_CHANNEL
#include "two_cells.h"

#define DECODED 9500 /* ticks from the start of a block's last frame until the DSP has it */
#define OTHER   60u  /* a carrier of the serving cell that isn't its BCCH's */

static struct {
	unsigned found, missed, blocks, late, asked;
	uint32_t next;    /* the block to come */
	uint32_t started; /* the first of the last PDCH command */
	bool answer;
} seen;
static uint32_t given; /* the last block read from the DSP */

static uint8_t usf_of(uint32_t block) {
	return (uint8_t)((block * 5u + block / 13u) % 7u);
}

/* ---- the DSP's packet mode ---- */

/* The last block the DSP has. */
static uint32_t decoded(void) {
	int64_t now = air.start + (air.in_mid ? air.mid : 0);
	/* The search's frame starts early. */
	uint32_t fn = (uint32_t)((air.start - a.zero - l1.pdch_tn * (int64_t)TS + FRAME / 2) / FRAME);

	while (!l1_pdch_block_start(fn) || a.zero + (fn + 3) * (int64_t)FRAME + l1.pdch_tn * (int64_t)TS + DECODED > now)
		fn--;
	return fn;
}

int l1_dsp_pdch(unsigned int tsc, unsigned int usf, uint32_t fn) {
	(void)tsc;
	(void)usf;
	if (air.pending)
		return -EBUSY;
	assert(l1_pdch_block_start(fn));
	channel.tch = true;
	channel.tn = l1.pdch_tn;
	air.tch = true;
	air.pending = 1;
	seen.started = fn;
	/* The record is empty: a block it had is lost. */
	if (l1_pdch_moved())
		given = decoded();
	else
		seen.next = 0;
	return 0;
}
bool l1_dsp_pdch_dl(uint8_t block[GSM_L1_PDCH_MAX], uint8_t *len, bool *good, bool *data, uint16_t *errors) {
	uint32_t fn = decoded();

	if (fn == given)
		return false;
	given = fn;
	if (air.in_mid)
		seen.late++;
	memset(block, 0, GSM_L1_PDCH_MAX);
	block[0] = usf_of(fn);
	*len = GSM_L1_BLOCK_BYTES;
	*good = *data = true;
	*errors = 0;
	return true;
}
bool l1_dsp_pdch_ul_selected(void) { return false; }
void l1_dsp_pdch_ul(const uint8_t *block, uint8_t len, bool control) { (void)block; (void)len; (void)control; }
void l1_dsp_ptcch_burst(uint8_t bsic, bool wide) { (void)bsic; (void)wide; assert(0); }
void l1_dsp_ptcch_clear(void) { assert(0); }
bool l1_dsp_ptcch_octet(unsigned int index, uint8_t *octet) { (void)index; (void)octet; return false; }
unsigned int l1_dsp_mon_next(void) { return 0; }
void l1hw_dsp_staging_claim(void) {}
void l1hw_dsp_staging_release(void) {}
bool l1hw_dsp_staging_busy(void) { return false; }
void l1_win_interference(struct l1_win *w) { (void)w; made.interference = true; }

/* ---- the upper layers ---- */

static void look(const struct gsm_l1_msg *m) {
	switch (m->type) {
	case GSM_L1_NEIGH_ID_IND:
		if (m->neigh_id.bsic == GSM_L1_BSIC_NONE) {
			seen.missed++;
			return;
		}
		assert(m->neigh_id.cell.arfcn == b.arfcn && m->neigh_id.bsic == b.bsic);
		seen.found++;
		return;
	case GSM_L1_PDCH_DL_IND: /* every block, once and in its turn */
		assert(!seen.next || m->pdch_dl.fn == seen.next);
		assert(m->pdch_dl.usf == usf_of(m->pdch_dl.fn));
		seen.blocks++;
		seen.next = m->pdch_dl.fn + (m->pdch_dl.fn % 13 == 8 ? 5 : 4);
		return;
	case GSM_L1_PDCH_RTS_IND:
		seen.asked++;
		/* The block received while the DSP takes a command is read a frame later. */
		assert(!seen.next || m->pdch_rts.usf == usf_of(m->pdch_rts.fn - 13u) || m->pdch_rts.fn == seen.started + 9u);
		if (seen.answer) {
			struct gsm_l1_msg ul = {.type = GSM_L1_PDCH_UL_REQ, .pdch_ul = {.tn = m->pdch_rts.tn, .fn = m->pdch_rts.fn,
			                        .len = GSM_L1_BLOCK_BYTES, .block = {0x40}}};
			put(ul);
		}
		return;
	default:
		return;
	}
}

static int16_t level(uint16_t arfcn) {
	return fake_level(arfcn == a.arfcn ? 480 : 640, fake_gain[arfcn]);
}

static void allocate(uint16_t arfcn, uint8_t tn, uint8_t usf) {
	channel.carrier = arfcn;
	put((struct gsm_l1_msg){.type = GSM_L1_PDCH_REQ, .pdch_req = {.tn = tn, .tsc = 0xFF, .uplink = true,
	        .usf_assigned = true, .usf = usf, .start_fn = UINT32_MAX,
	        .assignment = {.fixed = true, .carrier.arfcn = arfcn}}});
}

static void neighbours(uint8_t n) {
	put((struct gsm_l1_msg){.type = GSM_L1_NEIGH_PM_REQ, .neigh_pm_req = {.n = n, .slots = {62}}});
}

static void transfer(uint16_t arfcn, uint8_t tn) {
	struct gsm_l1_msg power = {.type = GSM_L1_PDCH_PARAM_REQ, .pdch_param = {.timing_advance = 12, .tx_power = 7}};

	heard = look;
	monitored = level;
	memset(&seen, 0, sizeof(seen));
	memset(fake_gain, 0, sizeof(fake_gain));
	fake_agc_on = false;
	phone_on();
	fake_agc_on = true;
	put(power);
	allocate(arfcn, tn, 2);
	frames(40);
	assert(l1_pdch_moved() && l1_pdch_steady());
}

/* The channel goes on as if there were no search. */
static void check_channel(uint8_t tn, unsigned int multiframes) {
	seen.answer = true;
	frames(26);
	while (l1.fn % 26 != 1)
		frame();
	forget();
	memset(air.interference, 0, sizeof(air.interference));
	unsigned int blocks = seen.blocks, searches = air.searches;

	frames(26 * multiframes);
	assert(l1_pdch_moved() && l1.fn == frame_of(&a, air.start, tn));
	assert(seen.blocks == blocks + 6 * multiframes && !l1.pdch_stat.lost && !l1.pdch_stat.tx_late);
	for (unsigned int f = 0; f < 26; f++)
		assert(sent.f26[f] == (f % 13 == 12 ? 0 : multiframes));
	searches = air.searches - searches;
	if (channel.carrier == a.arfcn)
		assert(!air.interference[12] && !air.interference[25]);
	else
		assert(air.interference[12] == multiframes && air.interference[25] + searches == multiframes);
	seen.answer = false;
}

static void check_every_phase(void) {
	for (uint32_t ticks = 0; ticks < FRAME; ticks += 61) {
		uint8_t tn = ticks % 8;

		cells(ticks, ticks * 7);
		transfer(ticks % 3 ? OTHER : a.arfcn, tn);
		neighbours(1);
		check_channel(tn, 46);
		assert(seen.found >= 2 && !seen.missed && seen.late);
	}
}

/* Frame 25 is the search's, but for the one it waits for the SCH in; without neighbours the
 * interference's. */
static void check_sharing(void) {
	cells(4000, 99);
	transfer(OTHER, 3);
	check_channel(3, 8);
	assert(!air.searches && air.interference[25] == 8 && !seen.late);
	b.on = false;
	neighbours(1);
	check_channel(3, 4); /* its level comes first */
	check_channel(3, 22);
	assert(!air.interference[25] && seen.missed && !seen.found);
	b.on = true;
	check_channel(3, 44);
	assert(seen.found && air.interference[25] >= seen.found - 1 && air.interference[25] <= seen.found + 1);
}

/* The release, another allocation, another timeslot and a new list at every frame of a search. */
static void check_changes(void) {
	for (unsigned int at = 0; at < 390; at++)
		for (unsigned int what = 0; what < 4; what++) {
			uint8_t tn = 3;

			cells(2500, 17);
			transfer(OTHER, tn);
			neighbours(1);
			frames(130 + at);
			unsigned int searches = air.searches, held = l1.pdch_stat.arm_setup;

			if (what == 0)
				put((struct gsm_l1_msg){.type = GSM_L1_PDCH_REQ, .pdch_req.tn = GSM_L1_PDCH_NONE});
			else if (what == 1)
				allocate(OTHER, tn, 5);
			else if (what == 2)
				allocate(OTHER, tn = 6, 2);
			else
				neighbours(1);
			if (what) {
				frames(10); /* the end of a frame's search, and the change */
				if (what == 1)
					assert(l1.pdch_stat.arm_setup == held);
				searches = air.searches;
				while (what == 2 && air.searches == searches)
					frame();
				assert(what != 2 || air.fcch); /* the SCH's place was the old timeslot's */
				frames(60);
				check_channel(tn, 40);
				assert(seen.found && !seen.missed);
				continue;
			}
			for (unsigned int i = 0; l1_pdch_busy(); i++) {
				assert(i < 12);
				frame();
			}
			searches = air.searches;
			frames(60);
			assert(air.searches == searches && l1.mode == L1_MODE_CAMP);
			assert(l1.fn == frame_of(&a, air.start, 0));
		}
}

static void check_late_frame(void) {
	cells(800, 500);
	transfer(OTHER, 6);
	neighbours(1);
	delay_frame = true;
	unsigned int before = air.searches;
	frames(26 * 12);
	assert(air.searches == before && l1_pdch_steady());
	delay_frame = false;
	frames(26 * 16);
	assert(air.searches > before && l1_pdch_steady());
}

int main(void) {
	check_late_frame();
	check_every_phase();
	check_sharing();
	check_changes();
	return 0;
}
