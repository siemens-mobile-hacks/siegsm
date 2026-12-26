/* SPDX-License-Identifier: MIT */
/* Handovers between two cells (l1_handover.c). */
#include "two_cells.h"

static void on_channel(bool tch, uint8_t tn, uint8_t sub) {
	phone_on();
	establish(&a, tch, tn, sub, 5, 9);
	frames(40);
	l1.pwrc = l1.dtx_full = true; /* as the cell's SI6 gave them */
	l1.dtx_on = true;
	data();
	frames(110);
	assert(sent.normal && !sent.access && sent.ta == 5 && sent.pcl == 9 && sent.blocks);
}

/* To the end of the search: nothing goes out from the channel's end on. */
static void search(uint8_t bsic) {
	step(GSM_L1_HANDOVER_SYNC, b.arfcn, bsic, 0, false);
	for (unsigned int i = 0; l1.ho.phase != L1_HO_SYNC; i++) {
		assert(i <= 31);
		frame();
	}
	forget();
	channel.cell = NULL;
	for (unsigned int i = 0; !events[GSM_L1_HANDOVER_FOUND] && !events[GSM_L1_HANDOVER_FAILED]; i++) {
		assert(i < 870);
		frame();
	}
	assert(!sent.normal && !sent.access);
}

/* Back on the old channel: the bursts are on its frames again, as burst() checks. */
static void check_return(bool tch, uint8_t tn, uint8_t sub) {
	struct channel left = channel;
	unsigned int accesses = sent.access;

	step(GSM_L1_HANDOVER_RETURN, 0, 0, 0, false);
	establish(&a, tch, tn, sub, 5, 9);
	/* The channel left may take until its next block to stop, but is silent at once. */
	struct channel back = channel;

	channel = left;
	for (unsigned int i = 0; l1.ho.phase != L1_HO_OFF || i == 0; i++) {
		assert(i <= 32);
		unsigned int normal = sent.normal;

		frame();
		assert(i < 1 || (sent.normal == normal && sent.access <= accesses + 1));
	}
	channel = back;
	assert(afc_written == 0x4D20 && afc_state == 'o');
	frames(40);
	assert(l1.dm && l1.cell.arfcn == a.arfcn && l1.bsic == a.bsic && l1.tsc == (a.bsic & 7u));
	assert(l1.fn == frame_of(&a, air.start, tch ? tn : 0));
	assert(l1.pwrc && l1.dtx_full && armed_band == GSM_L1_BAND_GSM900);
	forget();
	data();
	frames(110);
	assert(sent.normal && !sent.access && sent.ta == 5 && sent.pcl == 9 && sent.blocks);
	assert(tch || (received[L1_BLK_DED] && received[L1_BLK_SACCH]));
}

/* Waits for the first access burst and checks that nothing else goes out before `after` more. */
static void accesses(unsigned int after) {
	for (unsigned int i = 0; !sent.access; i++) {
		assert(i < 90);
		frame();
	}
	assert(events[GSM_L1_HANDOVER_STARTED] == 1);
	data();
	frames(after);
	assert(!sent.normal && !sent.blocks);
}

static void check_found(uint32_t ticks, uint32_t ahead) {
	const struct gsm_l1_msg *m = &got[GSM_L1_HANDOVER_FOUND];

	assert(events[GSM_L1_HANDOVER_FOUND] == 1 && !events[GSM_L1_HANDOVER_FAILED]);
	assert(m->handover_ind.ticks == ticks && m->handover_ind.frames == ahead % GSM_L1_HYPERFRAME);
	assert(l1.cell.arfcn == b.arfcn && l1.bsic == b.bsic && l1.tsc == (b.bsic & 7u));
	assert(afc_state == 'n');
	/* Without a channel nothing is received, so that nothing of this cell passes for the old one's. */
	frames(60);
	assert(!received[L1_BLK_BCCH] && !received[L1_BLK_PCH] && !sent.normal && !sent.access);
}

/* The cells' phase stays as it is, so a search that fails at one fails there every time. */
static void check_every_phase(void) {
	for (uint32_t ticks = 0; ticks < FRAME; ticks += 37) {
		cells(ticks, ticks * 13);
		on_channel(false, 0, ticks % 8);
		search(b.bsic);
		check_found(ticks, ticks * 13);
	}
}

/* A handover that isn't synchronised: access bursts until the network's timing advance. */
static void check_physical_information(bool from_tch, bool to_tch, uint8_t tn, uint32_t ticks, uint32_t ahead) {
	cells(ticks, ahead);
	on_channel(from_tch, 3, 2);
	search(b.bsic);
	check_found(ticks, ahead);
	step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, true);
	establish(&b, to_tch, tn, 5, 0, 11);
	accesses(to_tch ? 52 : 102);
	assert(sent.access >= (to_tch ? 46u : 8u) && sent.pcl == 11);
	assert(!events[GSM_L1_HANDOVER_SENT]);
	step(GSM_L1_HANDOVER_ADVANCE, 0, 0, 17, false);
	channel.ta = 17;
	frame();
	frame();
	forget();
	data();
	frames(110);
	assert(!sent.access && sent.normal && sent.blocks && sent.ta == 17);
	step(GSM_L1_HANDOVER_KEEP, 0, 0, 0, false);
	step(GSM_L1_HANDOVER_RETURN, 0, 0, 0, false); /* too late */
	frames(110);
	assert(l1.dm && l1.cell.arfcn == b.arfcn && l1.ho.phase == L1_HO_OFF);
}

/* A synchronised one: four bursts, then the channel with the advance worked out. */
static void check_synchronised(bool to_tch, uint8_t tn) {
	cells(7777, 1234);
	on_channel(true, 3, 0);
	search(b.bsic);
	check_found(7777, 1234);
	step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, false);
	establish(&b, to_tch, tn, 3, 21, 11);
	for (unsigned int i = 0; !events[GSM_L1_HANDOVER_SENT]; i++) {
		assert(i < 90 && !sent.normal && !sent.blocks);
		frame();
	}
	data();
	frames(110);
	assert(sent.access == 4 && sent.normal && sent.blocks && sent.ta == 21);

	/* The access may be left out. */
	on_channel(false, 0, 1);
	search(b.bsic);
	establish(&b, to_tch, tn, 3, 21, 11);
	frames(30);
	data();
	frames(110);
	assert(!sent.access && sent.normal && sent.blocks && sent.ta == 21);
}

/* The frame number and the frames' start are right however late the SCH's result is, and when the
 * interrupt comes too late to end the SCH's frame. */
static void check_slow_dsp(void) {
	for (unsigned int i = 0; i < 2 * 3 * 4; i++) {
		sch.unread = i % 4;
		sch.busy = i / 4 % 3;
		sch.late = i / 12;
		cells(4000, 777);
		on_channel(false, 0, 3);
		search(b.bsic);
		check_found(4000, 777);
	}
	memset(&sch, 0, sizeof(sch));
}

static void check_ways_back(void) {
	static const struct { bool tch; uint8_t tn, sub; } from[] = {{true, 0, 0}, {true, 6, 0}, {false, 0, 0}, {false, 0, 7}};

	for (unsigned int i = 0; i < 4; i++) {
		bool tch = from[i].tch;
		uint8_t tn = from[i].tn, sub = from[i].sub;

		for (uint32_t ticks = 0; ticks < FRAME; ticks += 1111) {
			cells(ticks, 100000 + ticks);
			/* In the middle of the search. */
			for (unsigned int n = 0; n < 30; n += 3) {
				on_channel(tch, tn, sub);
				step(GSM_L1_HANDOVER_SYNC, b.arfcn, b.bsic, 0, false);
				while (l1.ho.phase != L1_HO_SYNC)
					frame();
				channel.cell = NULL;
				frames(n);
				check_return(tch, tn, sub);
			}
			/* Right after it, and some time later. */
			on_channel(tch, tn, sub);
			search(b.bsic);
			frames(ticks % 13);
			check_return(tch, tn, sub);
			/* From the new channel, during its access and long after. */
			for (unsigned int n = 0; n < 4; n++) {
				bool to_tch = n & 1u;

				on_channel(tch, tn, sub);
				search(b.bsic);
				step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, true);
				establish(&b, to_tch, 4, 6, 0, 11);
				if (n < 2)
					frames(3 + ticks % 7);
				else
					accesses(70);
				check_return(tch, tn, sub);
			}
			/* And from a channel that was up, whose link failed. */
			on_channel(tch, tn, sub);
			search(b.bsic);
			establish(&b, true, 1, 0, 3, 11);
			frames(200);
			check_return(tch, tn, sub);
		}
	}
}

static void check_not_found(void) {
	cells(3000, 77);
	for (unsigned int i = 0; i < 2; i++) {
		on_channel(true, 2, 0);
		b.on = i == 1;
		/* No carrier, then another cell on it. */
		search(i ? b.bsic ^ 8u : b.bsic);
		assert(events[GSM_L1_HANDOVER_FAILED] == 1 && !events[GSM_L1_HANDOVER_FOUND]);
		/* Long enough for the receiver to be switched off. */
		frames(300);
		assert(!sent.normal && !sent.access);
		check_return(true, 2, 0);
	}
}

/* No answer and nobody who ends it: the bursts stop after a second. */
static void check_access_ends(void) {
	cells(5, 5);
	on_channel(true, 2, 0);
	search(b.bsic);
	step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, true);
	establish(&b, true, 7, 0, 0, 11);
	accesses(400);
	assert(sent.access == 217);
	unsigned int last = sent.access;

	frames(500);
	assert(sent.access == last && !sent.normal);
	check_return(true, 2, 0);
}

/* A release, a reset and a search in the middle of it end the handover. */
static void check_ends(void) {
	cells(1250, 9);
	for (unsigned int i = 0; i < 3; i++) {
		on_channel(true, 5, 0);
		search(b.bsic);
		step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, true);
		establish(&b, true, 1, 0, 0, 11);
		accesses(20);
		if (i == 0)
			put((struct gsm_l1_msg){.type = GSM_L1_DM_REL_REQ});
		else if (i == 1)
			put((struct gsm_l1_msg){.type = GSM_L1_RESET_REQ});
		else
			put((struct gsm_l1_msg){.type = GSM_L1_FBSB_REQ, .fbsb_req = {.cell.arfcn = a.arfcn}});
		for (unsigned int n = 0; n < 33; n++) {
			if (!l1.dm)
				channel.tch = false;
			if (i == 2 && !l1.dm)
				channel.cell = &a;
			frame();
		}
		forget();
		assert(l1.ho.phase == L1_HO_OFF && !l1.ho.access && !l1.dm);
		frames(100);
		assert(!sent.normal && !sent.access);
		assert(l1.mode == (i == 1 ? L1_MODE_IDLE : L1_MODE_CAMP));
	}
	/* Without a channel there is nothing to hand over. */
	phone_on();
	step(GSM_L1_HANDOVER_SYNC, b.arfcn, b.bsic, 0, false);
	frames(2);
	assert(events[GSM_L1_HANDOVER_FAILED] == 1 && l1.mode == L1_MODE_CAMP);
	step(GSM_L1_HANDOVER_RETURN, 0, 0, 0, false);
	step(GSM_L1_HANDOVER_ACCESS, 0, 0, REF, true);
	step(GSM_L1_HANDOVER_ADVANCE, 0, 0, 9, true);
	frames(2);
	assert(l1.ho.phase == L1_HO_OFF && !l1.ho.access && l1.mode == L1_MODE_CAMP);
}

int main(void) {
	check_slow_dsp();
	check_every_phase();
	for (unsigned int tn = 0; tn < 8; tn++)
		check_physical_information(tn & 1u, true, (uint8_t)tn, 1249 * tn, 40000 * tn + 3);
	check_physical_information(true, false, 0, 9999, GSM_L1_HYPERFRAME - 1);
	check_physical_information(false, false, 0, 4, 2);
	check_synchronised(true, 6);
	check_synchronised(false, 0);
	check_not_found();
	check_access_ends();
	check_ends();
	check_ways_back();
	return 0;
}
