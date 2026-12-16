#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check four-block cell broadcast reception over the local two-cell network."""

import re
import sys
import time

from gsmnet_call import SIEGSM, emu, read
from gsmnet_pair import Failure, check, pair_parser, run_pair, serving_cell

sys.path.insert(0, str(SIEGSM / "tools/gsmnet"))
from gsmnet import vty  # noqa: E402


def page(serial, text):
	# Uppercase letters, digits, space and carriage return have identical GSM-7 codes.
	bits = sum(ord(c) << (7 * i) for i, c in enumerate(text.ljust(93, "\r")))
	return serial.to_bytes(2, "big") + bytes([0, 50, 1, 0x11]) + bits.to_bytes(82, "little")


def command(phone, request, expected):
	check(emu, "serial", phone.name, "--send", f"fw89 cbch {request}\\r",
	      "--expect", "cbch: " + expected, "--timeout", "10")


def complete_block_set(log, first=32):
	blocks = {(int(fn), header) for fn, header in
	          re.findall(r"telephony: cbch fn (\d+) crc 0 header ([0-9a-f]{2})", log)}
	return any(fn % 408 == first and all((fn + 51 * i, h) in blocks
	           for i, h in enumerate(("20", "21", "22", "33"))) for fn, _ in blocks)


def check_paging(log, imsi):
	# One combined CCCH, no reserved blocks. Both positions in the
	# nine-multiframe period must be free of even failed CBCH attempts.
	group = int(imsi[-3:]) % 27
	blocked = {g // 3 for g in (group, (group + 2) % 27) if g % 3 == 0}
	for fn in map(int, re.findall(r"telephony: cbch fn (\d+) crc ", log)):
		if (fn % 2715648) // 51 % 9 in blocked:
			raise Failure(f"CBCH overlaps protected paging multiframe at {fn}")


def scenario(phones, folder, first=32, unreserved=False):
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
		response = vty("bsc", f"bts {cell} smscb-command default 4 {page(serial, text).hex()}")
		if response.strip() not in ("", "OsmoBSC#"):
			raise Failure(f"BSC response {response}")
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
		command(phone, "off", "off 0")


if __name__ == "__main__":
	parser = pair_parser(__doc__, "gsmnet-cbch")
	parser.add_argument("--sdcch8", nargs="?", const=1, type=int, choices=range(1, 4),
	                    help="use SDCCH/8 on this timeslot (default TN1)")
	parser.add_argument("--unreserved", action="store_true",
	                    help="exercise block zero paging conflicts (requires --sdcch8)")
	args = parser.parse_args()
	if args.unreserved and not args.sdcch8:
		parser.error("--unreserved requires --sdcch8")
	args.cbch_combined = not args.sdcch8
	try:
		result = run_pair(parser, args, lambda phones, folder: scenario(phones, folder, 8 if args.sdcch8 else 32, args.unreserved))
	except Failure as error:
		print(f"FAIL {error}")
		sys.exit(1)
	if not result:
		print("PASS cell broadcast reception on both phones")
	sys.exit(result)
