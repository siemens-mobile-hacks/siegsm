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


def channel(imsi):
	# trxmux allocates by connection order, which can differ from launch order.
	matches = []
	for item in re.split(r"(?m)^BTS ", vty("bsc", "show lchan")):
		m = re.match(r"([01]), TRX 0, Timeslot ([0-7]), Lchan 0: Type TCH_F\b", item)
		if (m and "State: ESTABLISHED" in item and
		        re.search(rf"\bIMSI: {re.escape(imsi)}\b", item)):
			matches.append((int(m[1]), int(m[2])))
	return matches[0] if len(matches) == 1 else None


def move(caller, receiver):
	sustain((caller, receiver), 2)
	original = channel(caller.imsi)
	if not original:
		raise Failure(f"{caller.board} missing unique established TCH/F")
	bts, _ = original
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
	# Releasing the old TCH is expected, losing the call is not. Keep
	# byte offsets into the serial log even when lines contain ANSI escapes.
	data = caller.log.read_bytes()[caller.pos:]
	start = data.find(assigned.group().encode())
	if start < 0 or b"telephony: call ended" in data[:start]:
		raise Failure(f"{caller.board} call lost during reassignment")
	ends = re.findall(rb"telephony: tch end .*? bad=(\d+)\b", data[:start])
	if ends != [b"0"]:
		raise Failure(f"{caller.board} old TCH release failures {ends}")
	caller.pos += start
	new = int(assigned.group(1))
	if new == old:
		raise Failure(f"{caller.board} stayed on TN{old}")
	deadline = time.monotonic() + 30
	while time.monotonic() < deadline:
		if active_slots(bts) == [new] and channel(caller.imsi) == (bts, new):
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
