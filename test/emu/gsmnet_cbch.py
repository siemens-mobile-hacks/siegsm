#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check four-block cell broadcast reception over the local two-cell network."""

import re
import sys
import time

from gsmnet_call import SIEGSM, emu, read
from gsmnet_pair import Failure, check, pair_parser, run_pair

sys.path.insert(0, str(SIEGSM / "tools/gsmnet"))
from gsmnet import cell_values, vty  # noqa: E402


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


def scenario(phones, folder, first=32):
	for phone in phones:
		command(phone, "subscribe 50", "subscribe 0")
	cells = {str(cell_values(i)["ARFCN"]): i for i in range(len(phones))}
	for phone in phones:
		phone.await_line(r"telephony: registered 001-01 signal [1-9]", timeout=180)
		sync = re.findall(r"telephony: fbsb (\d+) fn=\d+ result=0\b", read(phone.log))
		if not sync or sync[-1] not in cells:
			raise Failure(f"{phone.board} missing a distinct serving cell in {phone.log}")
		cell = cells.pop(sync[-1])
		serial = 0x4011 + cell
		text = phone.board.upper() + " CELL BROADCAST " + "0123456789" * 6
		response = vty("bsc", f"bts {cell} smscb-command default 4 {page(serial, text).hex()}")
		if response.strip() not in ("", "OsmoBSC#"):
			raise Failure(f"BSC response {response}")
		deadline = time.monotonic() + 90
		while time.monotonic() < deadline:
			pos = phone.log.stat().st_size
			command(phone, "read 1", r"(?:read -2|id=.*\r?\n)")
			answer = read(phone.log, pos)
			if re.search(rf"cbch: id=50 serial={serial} page=1/1 text={text}\r?\n", answer):
				if not complete_block_set(read(phone.log), first):
					raise Failure(f"{phone.board} missing four clean CBCH blocks in {phone.log}")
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
	parser.add_argument("--sdcch8", nargs="?", const=1, type=int, choices=range(1, 8),
	                    help="use SDCCH/8 on this timeslot (default TN1)")
	args = parser.parse_args()
	args.cbch_combined = not args.sdcch8
	try:
		result = run_pair(parser, args, lambda phones, folder: scenario(phones, folder, 8 if args.sdcch8 else 32))
	except Failure as error:
		print(f"FAIL {error}")
		sys.exit(1)
	if not result:
		print("PASS cell broadcast reception on both phones")
	sys.exit(result)
