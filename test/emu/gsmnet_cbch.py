#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check four-block cell broadcast reception over the local two-cell network."""

import re
import sys
import time

from gsmnet_access import paging_count, request_reference
from gsmnet_call import SIEGSM, emu, read
from gsmnet_pair import Failure, check, pair_parser, run_pair, serving_cell

sys.path.insert(0, str(SIEGSM / "tools/gsmnet"))
from gsmnet import vty  # noqa: E402


def page(serial, text, topic=50, index=1, total=1):
	# Uppercase letters, digits, space and carriage return have identical GSM-7 codes.
	bits = sum(ord(c) << (7 * i) for i, c in enumerate(text.ljust(93, "\r")))
	return serial.to_bytes(2, "big") + bytes([0, topic, 1, index << 4 | total]) + bits.to_bytes(82, "little")


def command(phone, request, expected):
	check(emu, "serial", phone.name, "--send", f"fw89 cbch {request}\\r",
	      "--expect", "cbch: " + expected, "--timeout", "10")


def complete_block_set(log, first=32):
	blocks = {(int(fn), header) for fn, header in
	          re.findall(r"telephony: cbch fn (\d+) crc 0 header ([0-9a-f]{2})", log)}
	return any(fn % 408 == first and all((fn + 51 * i, h) in blocks
	           for i, h in enumerate(("20", "21", "22", "33"))) for fn, _ in blocks)


def protected(imsi):
	# One combined CCCH, no reserved blocks. Both positions in the
	# nine-multiframe period must be free of even failed CBCH attempts.
	group = int(imsi[-3:]) % 27
	return {g // 3 for g in (group, (group + 2) % 27) if g % 3 == 0}


def check_paging(log, imsi):
	blocked = protected(imsi)
	for fn in map(int, re.findall(r"telephony: cbch fn (\d+) crc ", log)):
		if (fn % 2715648) // 51 % 9 in blocked:
			raise Failure(f"CBCH overlaps protected paging multiframe at {fn}")


def broadcast(cell, mode, data):
	response = vty("bsc", f"bts {cell} smscb-command {mode} 4 {data.hex()}")
	if response.strip() not in ("", "OsmoBSC#"):
		raise Failure(f"BSC response {response}")


def skipped_page(log, first):
	"""One rejected header, one silent page and two full pages in the next slots."""
	blocks = [(int(fn), int(crc), header) for fn, crc, header in
	          re.findall(r"telephony: cbch fn (\d+) crc (\d+) header ([0-9a-f]{2})", log)]
	for start, (fn, crc, header) in enumerate(blocks):
		if fn % 408 != first or crc or header != "20":
			continue
		expected = [(fn + n * 408 + i * 51, 0, h)
		            for n in (2, 3) for i, h in enumerate(("20", "21", "22", "33"))]
		if blocks[start + 1:start + 9] == expected:
			return fn
	return None


def multipage(phone, cell, first, serial):
	# A complete single page has already verified the receiver and its
	# subscription. Queue two one-shot pages on an unrelated topic and
	# a subscribed pair, with its last page replacing the repeating default.
	pos = phone.log.stat().st_size
	texts = (phone.board.upper() + " FIRST " + "0123456789" * 6,
	         phone.board.upper() + " SECOND " + "9876543210" * 6)
	for index in (1, 2):
		broadcast(cell, "normal", page(serial + 1, "UNSUBSCRIBED", 51, index, 2))
	broadcast(cell, "normal", page(serial, texts[0], 50, 1, 2))
	broadcast(cell, "default", page(serial, texts[1], 50, 2, 2))
	deadline = time.monotonic() + 90
	while time.monotonic() < deadline:
		fn = skipped_page(read(phone.log, pos), first)
		if fn is not None:
			break
		time.sleep(1)
	else:
		raise Failure(f"{phone.board} missing rejected header, skipped page or resumed blocks in {phone.log}")
	for index, text in enumerate(texts, 1):
		command(phone, f"read {index}", rf"id=50 serial={serial} page={index}/2 text={text}\r?\n")
	print(f"{phone.board} rejected FN {fn}, skipped {fn + 408}, received both pages from {fn + 816}", flush=True)


def protected_read(log, imsi, tn):
	# During the first four multiframes a real block-zero CCCH and the
	# TN1-3 CBCH overlap in two frames. Require a successful CCCH read.
	for fn, slot in re.findall(r"telephony: cbch pch fn (\d+) tn (\d+)", log):
		fn = int(fn) % 2715648
		if (int(slot) == tn and fn % 51 == 6 and fn % 408 < 204 and
		        fn // 51 % 9 in protected(imsi)):
			return fn
	return None


def accepted_access(log, imsi, before, after):
	if after != before + 1 or "PACCH match=1" in log:
		return None
	# No reserved AGCH blocks. Use the normal or extended paging group.
	group = int(imsi[-3:]) % 27
	positions = {g // 3 * 51 + (6, 12, 16)[g % 3] for g in (group, (group + 2) % 27)}
	for page in re.finditer(r"telephony: ccch page fn (\d+)", log):
		if int(page[1]) % 2715648 % 459 not in positions:
			continue
		for rach in re.compile(r"telephony: rach fn (\d+) ra ([89][0-9a-f])").finditer(log, page.end()):
			ref = request_reference(int(rach[1]), int(rach[2], 16))
			grant = re.search(rf"circuit assignment fn (\d+) ref {ref}\b", log[rach.end():])
			if not grant:
				continue
			rest = log[rach.end() + grant.end():]
			if re.search(r"'RR_EST_IND'[^\n]*sapi 0.*?'RR_REL_IND'[^\n]*sapi 0", rest, re.S):
				return f"page FN {page[1]}, RACH {rach[1]}, grant {grant[1]} ref {ref}"
	return None


def loaded(phone, cell, tn, serial):
	before = paging_count(vty("msc", "show rate-counters"))
	offset = phone.log.stat().st_size
	reply = vty("msc", f"subscriber imsi {phone.imsi} paging")
	if "paging subscriber" not in reply or "failed" in reply:
		raise Failure(f"MSC paging request: {reply}")
	deadline = time.monotonic() + 90
	while time.monotonic() < deadline:
		events = read(phone.log, offset)
		after = paging_count(vty("msc", "show rate-counters"))
		access = accepted_access(events, phone.imsi, before, after)
		if access:
			print(f"{phone.board} {access}, MSC accepted {after}, released", flush=True)
			break
		time.sleep(0.5)
	else:
		raise Failure(f"{phone.board} unverified access, MSC {before} -> {after}, see {phone.log}")

	# Change the serial and body only after RR release. A cached page from
	# before access or blocks decoded in the previous camp cannot pass.
	offset = phone.log.stat().st_size
	text = phone.board.upper() + " RESUMED " + "9876543210" * 6
	broadcast(cell, "default", page(serial, text))
	deadline = time.monotonic() + 180
	while time.monotonic() < deadline:
		log = read(phone.log)
		check_paging(log, phone.imsi)
		fn = protected_read(log, phone.imsi, tn)
		if fn is not None and complete_block_set(read(phone.log, offset), 8):
			pos = phone.log.stat().st_size
			command(phone, "read 1", r"(?:read -2|id=.*\r?\n)")
			if re.search(rf"cbch: id=50 serial={serial} page=1/1 text={text}\r?\n", read(phone.log, pos)):
				print(f"{phone.board} protected FN {fn} TN{tn}, resumed serial {serial}", flush=True)
				return
		time.sleep(1)
	raise Failure(f"{phone.board} missing protected read or fresh CBCH after access in {phone.log}")


def scenario(phones, folder, first=32, unreserved=False, check_multi=False, loaded_tn=None):
	if unreserved:
		config = vty("bsc", "show running-config")
		for setting in ("bs-ag-blks-res 0", "bs-pa-mfrms 9"):
			if config.count("channel-description " + setting) != len(phones):
				raise Failure(f"BSC did not apply {setting} on every cell")
	for phone in phones:
		command(phone, "subscribe 50", "subscribe 0")
	cells = set(range(len(phones)))
	for phone in phones:
		phone.await_line(r"telephony: registered 001-01 signal [1-9]", timeout=180)
		cell = serving_cell(read(phone.log))
		if cell not in cells:
			raise Failure(f"{phone.board} missing a distinct serving cell in {phone.log}")
		cells.remove(cell)
		serial = 0x4011 + cell
		text = phone.board.upper() + " CELL BROADCAST " + "0123456789" * 6
		broadcast(cell, "default", page(serial, text))
		deadline = time.monotonic() + (180 if unreserved else 90)
		while time.monotonic() < deadline:
			pos = phone.log.stat().st_size
			command(phone, "read 1", r"(?:read -2|id=.*\r?\n)")
			answer = read(phone.log, pos)
			if re.search(rf"cbch: id=50 serial={serial} page=1/1 text={text}\r?\n", answer):
				if not complete_block_set(read(phone.log), first):
					raise Failure(f"{phone.board} missing four clean CBCH blocks in {phone.log}")
				if unreserved:
					check_paging(read(phone.log), phone.imsi)
				print(f"{phone.board} received serial {serial} on topic 50", flush=True)
				break
			if "cbch: read -2" not in answer:
				raise Failure(f"{phone.board} unexpected broadcast in {phone.log}")
			time.sleep(2)
		else:
			raise Failure(f"{phone.board} missing broadcast in {phone.log}")
		if check_multi:
			multipage(phone, cell, first, serial + 16)
		if loaded_tn:
			loaded(phone, cell, loaded_tn, serial + 16)
		command(phone, "off", "off 0")


if __name__ == "__main__":
	parser = pair_parser(__doc__, "gsmnet-cbch")
	parser.add_argument("--sdcch8", nargs="?", const=1, type=int, choices=range(1, 4),
	                    help="use SDCCH/8 on this timeslot (default TN1)")
	mode = parser.add_mutually_exclusive_group()
	mode.add_argument("--multipage", action="store_true",
	                  help="verify whole-page skip and two-page reception at consecutive opportunities")
	mode.add_argument("--unreserved", action="store_true",
	                    help="exercise block zero paging conflicts (requires --sdcch8)")
	mode.add_argument("--loaded", action="store_true",
	                  help="page both subscribers and verify access and resumption (requires --sdcch8)")
	args = parser.parse_args()
	if args.loaded:
		args.unreserved = True
	if args.unreserved and not args.sdcch8:
		parser.error("--unreserved and --loaded require --sdcch8")
	args.cbch_combined = not args.sdcch8
	try:
		result = run_pair(parser, args, lambda phones, folder: scenario(
			phones, folder, 8 if args.sdcch8 else 32, args.unreserved, args.multipage,
		args.sdcch8 if args.loaded else None))
	except Failure as error:
		print(f"FAIL {error}")
		sys.exit(1)
	if not result:
		print("PASS cell broadcast reception on both phones")
	sys.exit(result)
