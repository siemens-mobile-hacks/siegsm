#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Require single-slot GPRS allocation after two-phase packet access on each cell."""

import re
import sys
import time

from gsmnet_call import read
from gsmnet_pair import Failure, pair_parser, run_pair


def allocation(log, pcu):
	# The first mask describes the temporary single block, not the final TBF.
	for block in re.finditer(r"Allocated a single block at SBFn=(\d+) TRX=\d+ TS=([0-7])", pcu):
		fn, tn = block.groups()
		cnf = re.search(rf"gprs ul block cnf fn {fn} tn {tn}\b", log)
		if not cnf:
			continue
		window = pcu[block.end():].split("Allocated a single block", 1)[0]
		request = re.search(rf"ts={tn}\) FN={fn} PKT RESOURCE REQ: .*SBA", window)
		if not request:
			continue
		window = window[request.end():].split("PKT RESOURCE REQ:", 1)[0]
		decision = re.search(r"Slot Allocation [^\n]*for class 1\b", window)
		if not decision:
			continue
		grant = re.search(r"Allocated: [^\n]*ul_slots = ([0-9a-fA-F]+)", window[decision.end():])
		if not grant:
			continue
		mask = int(grant[1], 16)
		if not mask or mask > 128 or mask & (mask - 1):
			raise Failure(f"PCU gave class 1 uplink mask {mask:02x}")
		after = log[cnf.end():].split("telephony: rach fn", 1)[0]
		applied = re.search(r"gprs uplink tbf tn ([0-7]) ul=([0-9a-f]{2})", after)
		if applied and int(applied[2], 16):
			if int(applied[2], 16) != mask or 1 << int(applied[1]) != mask:
				raise Failure(f"{applied[0]} disagrees with PCU mask {mask:02x}")
			return f"request FN {fn} TN{tn}, class 1, grant TN{applied[1]} mask {mask:02x}"


def scenario(phones, folder):
	for cell, phone in enumerate(phones):
		deadline = time.monotonic() + 180
		path = folder / f"pcu{cell}.log"
		while time.monotonic() < deadline:
			log = read(phone.log)
			if re.search("PANIC|up_assert", log):
				raise Failure(f"phone failure in {phone.log}")
			if "gprs ul block cnf" in log:
				result = allocation(log, read(path))
				if result:
					print(phone.board, result, flush=True)
					break
			time.sleep(1)
		else:
			raise Failure(f"{phone.board} missing class 1 request and grant in {phone.log} and {path}")


if __name__ == "__main__":
	parser = pair_parser(__doc__, "gsmnet-access")
	try:
		result = run_pair(parser, parser.parse_args(), scenario, two_phase=True)
	except Failure as error:
		print(f"FAIL {error}")
		sys.exit(1)
	if not result:
		print("PASS two-phase packet allocation on EL71 and S75")
	sys.exit(result)
