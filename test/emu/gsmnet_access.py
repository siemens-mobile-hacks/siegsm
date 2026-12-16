#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify two-phase grants or the one-phase capability and handset slot on each cell."""

import re
import sys
import time

from gsmnet_call import SIEGSM, read
from gsmnet_pair import Failure, pair_parser, run_pair, serving_cell

sys.path.insert(0, str(SIEGSM / "tools/gsmnet"))


def request_reference(fn, ra):
	"""TS 44.018 Request Reference, including the reduced RACH frame number."""
	return bytes((ra, ((fn // 1326) % 32) << 3 | (fn % 51) >> 3,
	              ((fn % 51) & 7) << 5 | fn % 26)).hex()


def access_assignment(log, tn):
	"""Pair the actual request with a grant, even if a retry intervened."""
	requests = {}
	matched = None
	for event in re.finditer(r"rach fn (\d+) ra (7[0-9a-f])\b|"
	                         r"packet assignment fn (\d+) tn ([0-7]) ref ([0-9a-f]{6})\b|"
	                         r"gprs pdch released", log):
		if event[1]:
			requests[request_reference(int(event[1]), int(event[2], 16))] = event[1]
		elif event[3]:
			if event[4] == tn and event[5] in requests:
				matched = (requests[event[5]], event[3], event[5])
		else:
			requests.clear()
			matched = None
	return matched


def allocation(log, pcu):
	# The first mask describes the temporary single block, not the final TBF.
	for block in re.finditer(r"Allocated a single block at SBFn=(\d+) TRX=\d+ TS=([0-7])", pcu):
		fn, tn = block.groups()
		cnf = re.search(rf"gprs ul block cnf fn {fn} tn {tn}\b", log)
		if not cnf:
			continue
		assignment = access_assignment(log[:cnf.start()], tn)
		if not assignment:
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
			polls = rf"Scheduled UL Assignment polling on PACCH \(FN=(\d+), TS={tn}\)"
			for poll in re.compile(polls).finditer(window, decision.end() + grant.end()):
				ack = rf"FN={poll[1]} Rx Packet Control Ack \(reason=UL_ASS\)"
				if re.search(ack, window[poll.end():]):
					return (f"RACH {assignment[0]}, IA {assignment[1]} ref {assignment[2]}, "
					        f"request FN {fn} TN{tn}, class 1, grant TN{applied[1]} "
					        f"mask {mask:02x}, ACK FN {poll[1]}")


def access_trace(log, pcu):
	slots = re.findall(r"Allocated a single block at SBFn=(\d+) TRX=\d+ TS=([0-7])", pcu)
	events = re.findall(r"telephony: (?:rach fn|packet assignment fn|gprs pdch tn|gprs uplink tbf|gprs ul block)[^\r\n]*", log)
	seen = ", ".join(f"{fn}/TN{tn}" for fn, tn in slots[-4:]) or "none"
	return f"PCU reservations {seen}, phone events {events[-8:]}"


def downlink(pcu, imsi, log):
	# A one-phase RACH carries no class. Inspect the subsequent BSSGP capability.
	access = pcu.find("(one phase packet access)")
	if access < 0:
		return None
	window = pcu[access:]
	for match in re.finditer(r"Got downlink MS class (\d+)/(\d+)\b", window):
		block = window[match.end():].split("Got downlink MS class", 1)[0]
		if not re.search(rf"IMSI[: -]+{imsi}\b", block):
			continue
		if match.groups() != ("1", "0"):
			raise Failure(f"unexpected {match[0]} for {imsi}")
		grant = re.search(rf"TBF\(DL:[^\n]*IMSI-{imsi}:[^\n]*Allocated: [^\n]*"
		                  r"ul_slots = ([0-9a-fA-F]+), dl_slots = ([0-9a-fA-F]+)", block)
		if not grant:
			continue
		ul, dl = (int(x, 16) for x in grant.groups())
		if not 0 < dl <= 255 or not 0 <= ul <= 255 or ul & (ul - 1):
			raise Failure(f"unexpected masks ul={ul:02x} dl={dl:02x}")
		slot = re.search(rf"gprs downlink tbf tn ([0-7]) ul={ul:02x} dl={dl:02x}\b", log)
		if not slot:
			continue
		bit = 1 << int(slot[1])
		if not dl & bit or (ul and ul != bit):
			raise Failure(f"slot outside the common allocation: {slot[0]}")
		warning = " (PCU grant exceeds class 1)" if dl & (dl - 1) else ""
		return f"one-phase class 1/0, TN{slot[1]} mask {dl:02x}{warning}"


def paging_count(output):
	match = re.search(r"\bpaging_resp:accepted:\s+(\d+)\b", output)
	if not match:
		raise Failure("MSC has no accepted paging response counter")
	return int(match[1])


def answered_page(log, before, after):
	if after != before + 1:
		return False
	# Match the handset's subscriber-checked PACCH path on the same transfer.
	window = log.split("gprs pdch tn ", 1)[0]
	return bool(re.search(r"PACCH match=1\b.*?PACCH RR result 0 age \d+ ms.*?telephony: rach fn \d+ ra [0-9a-f]{2}", window, re.S))


def pageable(log):
	states = re.findall(r"telephony: ((?:un)?registered)\b", log)
	if not states or states[-1] != "registered":
		return False
	active = log.rsplit("gprs pdch released", 1)[-1]
	masks = re.findall(r"gprs (?:downlink|uplink) tbf tn [0-7] ul=.. dl=([0-9a-f]{2})", active)
	return bool("gprs pdch tn " in active and masks and int(masks[-1], 16))


def page_during_transfer(phones, board):
	from gsmnet import vty
	phone = next(p for p in phones if p.board == board)
	before = paging_count(vty("msc", "show rate-counters"))
	deadline = time.monotonic() + 130
	while time.monotonic() < deadline:
		log = read(phone.log)
		if pageable(log):
			break
		time.sleep(0.1)
	else:
		raise Failure(f"{board}: no downlink transfer for paging")
	offset = phone.log.stat().st_size
	reply = vty("msc", f"subscriber imsi {phone.imsi} paging")
	if "paging subscriber" not in reply or "failed" in reply:
		raise Failure(f"MSC paging request: {reply}")
	print(f"{board} paging on PDCH, MSC accepted {before} so far", flush=True)
	deadline = time.monotonic() + 45
	while time.monotonic() < deadline:
		events = read(phone.log, offset)
		after = paging_count(vty("msc", "show rate-counters"))
		if answered_page(events, before, after):
			print(f"{board} PACCH page led to RACH and MSC acceptance {after}")
			return
		time.sleep(0.5)
	raise Failure(f"{board}: no verified PACCH response, MSC {before} -> {after}, see {phone.log}")


def scenario(phones, folder, *, one_phase=False, packet=False):
	pending = list(phones)
	cells = set()
	deadline = time.monotonic() + 180
	while pending and time.monotonic() < deadline:
		for phone in pending[:]:
			log = read(phone.log)
			if re.search("PANIC|up_assert", log):
				raise Failure(f"phone failure in {phone.log}")
			cell = serving_cell(log)
			if cell is None or "gprs ul block cnf" not in log:
				continue
			pcu = read(folder / f"pcu{cell}.log")
			if one_phase:
				result = downlink(pcu, phone.imsi, log)
				if not re.search(r"telephony: registered 001-01 signal [1-9]", log):
					continue
			else:
				result = allocation(log, pcu)
			if result:
				if cell in cells:
					raise Failure(f"both phones reported cell {cell}")
				cells.add(cell)
				pending.remove(phone)
				print(phone.board, result, flush=True)
		if pending:
			time.sleep(1)
	if pending:
		missing = []
		for phone in pending:
			log = read(phone.log)
			cell = serving_cell(log)
			pcu = read(folder / f"pcu{cell}.log") if cell is not None else ""
			missing.append(f"{phone.board} cell {cell} {access_trace(log, pcu)} in {phone.log}")
		raise Failure("missing class 1 allocation or registration on " + " and ".join(missing))
	if packet:
		from gsmnet_cipher import packet_service
		for phone in phones:
			packet_service(phone)


if __name__ == "__main__":
	parser = pair_parser(__doc__, "gsmnet-access")
	parser.add_argument("--one-phase", action="store_true", help="check BSSGP class and downlink after attach")
	parser.add_argument("--page", choices=("el71", "s75"), help="page one subscriber during a downlink TBF")
	parser.add_argument("--packet", action="store_true", help="also require PDP, tunnel and timing checks")
	args = parser.parse_args()
	if args.page and (args.packet or args.one_phase):
		parser.error("--page is a separate two-phase paging test")
	args.trace_pcu = True
	try:
		def verify(phones, folder):
			if args.page:
				page_during_transfer(phones, args.page)
			else:
				scenario(phones, folder, one_phase=args.one_phase, packet=args.packet)
		result = run_pair(parser, args, verify, two_phase=not args.one_phase)
	except Failure as error:
		print(f"FAIL {error}")
		sys.exit(1)
	if not result:
		mode = "one-phase" if args.one_phase else "two-phase"
		if args.page:
			print(f"PASS circuit paging on PACCH on {args.page}")
			sys.exit(0)
		print(f"PASS {mode} packet allocation on EL71 and S75")
	sys.exit(result)
