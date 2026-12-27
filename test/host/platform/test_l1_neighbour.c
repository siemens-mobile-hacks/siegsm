/* SPDX-License-Identifier: MIT */
/* Neighbour cells identified in the idle frames of a call (l1_neighbour.c). */
#include "two_cells.h"

static struct {
	unsigned found, missed, reports;
	uint8_t bsic;
	uint16_t searched[16];
	unsigned n;
} seen;

static void look(const struct gsm_l1_msg *m) {
	if (m->type == GSM_L1_NEIGH_PM_IND)
		seen.reports++;
	if (m->type != GSM_L1_NEIGH_ID_IND)
		return;
	if (seen.n < 16)
		seen.searched[seen.n++] = m->neigh_id.cell.arfcn;
	if (m->neigh_id.bsic == GSM_L1_BSIC_NONE) {
		seen.missed++;
		return;
	}
	assert(m->neigh_id.cell.arfcn == b.arfcn);
	seen.found++;
	seen.bsic = m->neigh_id.bsic;
}

static int16_t level(uint16_t arfcn) {
	return (int16_t)(arfcn == a.arfcn ? 52 : 2 + (arfcn - 50) * 4);
}

static void neighbours(const uint16_t *arfcn, unsigned int n) {
	struct gsm_l1_msg m = {.type = GSM_L1_NEIGH_PM_REQ, .neigh_pm_req.n = (uint8_t)n};

	memcpy(m.neigh_pm_req.slots, arfcn, n * sizeof(*arfcn));
	put(m);
}

static void call(uint8_t tn) {
	heard = look;
	monitored = level;
	memset(&seen, 0, sizeof(seen));
	phone_on();
	establish(&a, true, tn, 0, 5, 9);
	frames(40);
}

/* The channel goes on as if there were no search. */
static void check_channel(uint8_t tn, unsigned int n) {
	forget();
	frames(n * 104u);
	assert(l1.dm_tch && l1.tch_phase == 2 && air.tch);
	assert(l1.fn == frame_of(&a, air.start, tn) && l1.cell.arfcn == a.arfcn);
	unsigned int idle = tn & 1 ? 12 : 25;

	for (unsigned int f = 0; f < 26; f++)
		assert(f == idle ? !L1_IDLE_FRAME_EMPTY || !sent.f26[f] : sent.f26[f] == n * 4u);
	assert(!L1_IDLE_FRAME_EMPTY || sent.monitors == n * 96u); /* none in the frame before it either */
}

static void check_every_phase(void) {
	static const uint16_t list[] = {62};

	for (uint32_t ticks = 0; ticks < FRAME; ticks += 61) {
		uint8_t tn = ticks % 8;

		cells(ticks, ticks * 7);
		call(tn);
		neighbours(list, 1);
		check_channel(tn, 12);
		assert(seen.reports && seen.found >= 2 && !seen.missed && seen.bsic == b.bsic);
	}
}

static void check_order(void) {
	/* 30 is the serving cell. Of the others the six strongest are 62, 58, 57, 56, 55 and 54. */
	static const uint16_t list[] = {50, 54, 30, 55, 56, 51, 62, 57, 58};
	static const uint16_t strongest[] = {54, 55, 56, 57, 58, 62};
	unsigned int count[sizeof(strongest) / sizeof(*strongest)] = {0};

	cells(4000, 99);
	call(2);
	neighbours(list, 9);
	check_channel(2, 60);
	assert(seen.n >= 12);
	for (unsigned int i = 0; i < 12; i++) {
		unsigned int k = 0;

		while (k < 6 && strongest[k] != seen.searched[i])
			k++;
		assert(k < 6);
		count[k]++;
	}
	for (unsigned int k = 0; k < 6; k++)
		assert(count[k] == 2);
	assert(seen.found && seen.missed);
}

/* Twenty periods without a report (9.6 s): nothing is sent any more. */
static void check_dead_layer3(void) {
	cells(4000, 99);
	call(2);
	layer3_dead = true;
	forget();
	frames(18 * 104);
	assert(sent.normal > 18 * 90);
	frames(4 * 104);
	forget();
	frames(4 * 104);
	assert(!sent.normal && l1.dm_tch);
	layer3_dead = false;
}

/* The idle frame of a half-rate channel is one of the other subchannel's or its own SACCH's. */
static void check_half_rate(void) {
	static const uint16_t list[] = {62};

	for (uint8_t sub = 0; sub < 2; sub++)
		for (uint32_t ticks = 0; ticks < FRAME; ticks += 1111) {
			cells(ticks, 31);
			heard = look;
			monitored = level;
			memset(&seen, 0, sizeof(seen));
			phone_on();
			channel_half(&a, 3, sub);
			frames(40);
			neighbours(list, 1);
			forget();
			frames(12 * 104);
			assert(seen.found >= 2 && !seen.missed && seen.bsic == b.bsic && sent.normal >= 13 * 48 - 2);
			assert(l1.fn == frame_of(&a, air.start, 3));
		}
}

static void check_silent_cell(void) {
	static const uint16_t list[] = {62};

	cells(777, 5);
	call(0);
	b.on = false;
	neighbours(list, 1);
	check_channel(0, 8);
	assert(seen.missed && !seen.found);
	b.on = true;
	check_channel(0, 8);
	assert(seen.found);
	/* Off the air between its FCCH and its SCH. */
	unsigned int found = seen.found, missed = seen.missed;

	for (unsigned int i = 0; seen.found == found; i++) {
		assert(i < 4000);
		b.on = !run.neighbour_sch && !next.neighbour_sch && l1.fn % 26 != 0 && l1.fn % 26 != 1;
		frame();
		if (seen.missed > missed)
			break;
	}
	assert(seen.missed > missed && seen.found == found);
}

/* No search without a list, and the release and a new list at every frame of one. */
static void check_ends(void) {
	static const uint16_t list[] = {62};

	cells(2500, 17);
	call(3);
	check_channel(3, 4);
	assert(!air.window && !seen.n);
	for (unsigned int at = 0; at < 60; at++) {
		call(3);
		neighbours(list, 1);
		frames(120 + at);
		neighbours(list, 1);
		frames(at % 3);
		put((struct gsm_l1_msg){.type = GSM_L1_DM_REL_REQ});
		unsigned int idles = air.idle;

		for (unsigned int i = 0; l1.dm; i++) {
			assert(i < 2);
			frame();
		}
		channel.tch = false;
		frames(4);
		assert(!l1.dm && !l1.dm_tch && air.idle == idles + 1);
		air.window = 0;
		frames(60);
		assert(!air.window && l1.mode == L1_MODE_CAMP);
		assert(l1.fn == frame_of(&a, air.start, 0));
	}
}

/* A frequency change holds the search back until its frame: a frame whose window was made before that
 * has a monitor and isn't cut. */
static void check_frequency_change(void) {
	static const uint16_t list[] = {62};

	for (unsigned int at = 0; at < 26; at++) {
		cells(2500, 17);
		call(2);
		neighbours(list, 1);
		frames(200);
		put((struct gsm_l1_msg){.type = GSM_L1_DM_FREQ_REQ, .dm_freq = {.assignment = {.fixed = true, .carrier.arfcn = a.arfcn},
		        .tsc = 3, .fn = (uint16_t)((l1.fn + 40 + at) % 42432u)}});
		frames(38 + at);
		assert(l1.freq_pending);
		while (l1.fn % 26 != 1)
			frame();
		check_channel(2, 12);
		assert(!l1.freq_pending && seen.found && !seen.missed);
	}
}

int main(void) {
	check_every_phase();
	check_dead_layer3();
	check_order();
	check_half_rate();
	check_silent_cell();
	check_ends();
	check_frequency_change();
	return 0;
}
