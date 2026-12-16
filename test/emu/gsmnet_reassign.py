#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Move the caller to a new full-rate timeslot in each direction on the local pair."""

import re
import sys
import time

from gsmnet_call import SIEGSM, read
from gsmnet_pair import Failure, call, pair_parser, run_pair, sustain

sys.path.insert(0, str(SIEGSM / "tools/gsmnet"))
from gsmnet import vty  # noqa: E402


def active_slots(bts):
	lines = vty("bsc", f"show lchan summary {bts} 0")
	return [int(tn) for tn in re.findall(
		rf"^BTS {bts}, TRX 0, Timeslot ([0-7]) .*?, Lchan 0, Type TCH[/_]F\b.*?State ESTABLISHED\b",
		lines, re.MULTILINE)]


def move(caller, receiver):
	sustain((caller, receiver), 2)
	bts = {"el71": 0, "s75": 1}[caller.board]
	before = active_slots(bts)
	history = re.findall(r"telephony: tch tn ([0-7]) ", read(caller.log, caller.pos))
	if len(before) != 1 or not history or before[0] != int(history[-1]):
		raise Failure(f"{caller.board} initial slots BSC {before}, phone {history}")
	old = before[0]
	caller.pos = caller.log.stat().st_size
	response = vty("bsc", f"bts {bts} trx 0 timeslot {old} sub-slot 0 assignment")
	if "%" in response:
		raise Failure(f"BSC assignment refused {response}")
	assigned = caller.await_line(r"telephony: tch tn ([0-7]) tsc [0-7] tch_mode \d+", timeout=30)
	new = int(assigned.group(1))
	if new == old:
		raise Failure(f"{caller.board} stayed on TN{old}")
	deadline = time.monotonic() + 30
	while time.monotonic() < deadline:
		if active_slots(bts) == [new]:
			print(f"{caller.board} BTS {bts} moved TN{old} to TN{new}", flush=True)
			return
		time.sleep(0.25)
	raise Failure(f"BTS {bts} did not establish TN{new} and free TN{old}")


def scenario(phones, folder):
	for first in (0, 1):
		call(phones[first], phones[1 - first], folder, 5, connected=move)
		for bts in (0, 1):
			if active_slots(bts):
				raise Failure(f"BTS {bts} retained an active speech channel")


if __name__ == "__main__":
	parser = pair_parser(__doc__, "gsmnet-reassign")
	try:
		result = run_pair(parser, parser.parse_args(), scenario)
	except Failure as error:
		print(f"FAIL {error}")
		sys.exit(1)
	if not result:
		print("PASS reassignment, sustained speech channels and release in both directions")
	sys.exit(result)
