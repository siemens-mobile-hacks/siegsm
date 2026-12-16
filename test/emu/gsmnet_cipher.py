#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Two FW89 phones register on an A5/1 network: authentication and ciphering.

The network is started with --a5 1: the MSC requires authentication (the virtual SIM's XOR test
algorithm) and sends a Ciphering Mode Command on the SDCCH of the location update; from then on
that channel is ciphered. Each phone must authenticate, get its location update accepted on the
ciphered channel and be registered with a TMSI. The serial log must show the three things on
each phone (AUTHENTICATION RESPONSE, LOCATION UPDATING ACCEPT and the TMSI), and the L1 bridge's
request counters must show that layer 1 was given a key: the request was misread until 2026-12-15
(the algorithm was taken from the header, the key was empty) and no FW89 phone could register on
a network that ciphers. --packet also checks PDP activation and --calls exercises both call
directions. The current mobile classmark advertises only A5/1.

  third_party/siegsm/test/emu/gsmnet_cipher.py --no-build
"""
import re
import sys

from gsmnet_call import emu
from gsmnet_pair import Failure, call, pair_parser, read, run_pair


def registered_ciphered(phone):
	# The request counters come with the report the debug console prints on request.
	emu("serial", phone.name, "--send", "fw89 telephony report\r", "--expect", "telephony: l1 requests",
	    "--timeout", "20")
	log = read(phone.log)
	for line in ("AUTHENTICATION RESPONSE", "LOCATION UPDATING ACCEPT", "TMSI REALLOCATION COMPLETE"):
		if line not in log:
			raise Failure(f"{phone.name}: no '{line}': the location update did not get through "
			              "authentication and ciphering")
	match = re.search(r"telephony: l1 requests .*crypto=(\d+)", log)
	if not match:
		raise Failure(f"{phone.name}: no 'telephony: l1 requests' line with a crypto count")
	print(f"{phone.board}: authenticated, location update accepted, TMSI, crypto requests "
	      f"{match.group(1)}", flush=True)
	if int(match.group(1)) == 0:
		raise Failure(f"{phone.name}: layer 1 was given no key")


def packet_service(phone):
	phone.await_line("Rx SM Activate PDP Context Accept", timeout=90)
	start = phone.log.stat().st_size
	result = emu("serial", phone.name, "--send", "fw89 net status\r", "--expect", "net: OK",
	             "--timeout", "20")
	log = read(phone.log, start)
	link = re.search(r"net: if fw89tun0 (\S+) RUNNING mtu", log)
	if result.returncode or not link or link.group(1).startswith("0.0.0.0/"):
		raise Failure(f"{phone.name}: no active PDP context: {log[-400:]}")
	print(f"{phone.board}: PDP active {link.group(1)}", flush=True)
	start = phone.log.stat().st_size
	result = emu("serial", phone.name, "--send", "fw89 radio\r", "--expect", "late_commit=",
	             "--timeout", "20")
	log = read(phone.log, start)
	timing = re.search(r"telephony: timing late_frame=(\d+) late_mid=(\d+) late_commit=(\d+)\b", log)
	if result.returncode or not timing:
		raise Failure(f"{phone.name}: no packet timing report: {log[-400:]}")
	print(f"{phone.board}: {timing.group()}", flush=True)
	if any(map(int, timing.groups())):
		raise Failure(f"{phone.name}: missed radio deadlines after packet activation")


def scenario(phones, folder, calls=False, packet=False):
	for phone in phones:
		phone.await_line(r"telephony: registered 001-01 signal [1-9]", timeout=420)
		phone.await_line(r"telephony: summary 30 ", timeout=150)
		phone.await_line(r"GMMREG-ATTACH\.confirm: Attach success", timeout=90)
	if packet:
		for phone in phones:
			packet_service(phone)
	if calls:
		call(*phones, folder, seconds=3)
		call(*reversed(phones), folder, seconds=3)
	for phone in phones:
		registered_ciphered(phone)


if __name__ == "__main__":
	parser = pair_parser(__doc__.splitlines()[0], "gsmnet-cipher")
	parser.set_defaults(a5="1")
	parser.add_argument("--packet", action="store_true", help="require an active PDP context on both phones")
	parser.add_argument("--calls", action="store_true",
	                    help="also dial both ways")
	args = parser.parse_args()
	if args.a5 != "1":
		parser.error("the mobile classmark supports only --a5 1")
	try:
		result = run_pair(parser, args, lambda p, f: scenario(p, f, args.calls, args.packet))
	except Failure as error:
		print(f"FAIL {error}")
		sys.exit(1)
	if result:
		sys.exit(result)
	print(f"PASS EL71 and S75 authenticated, registered and GPRS attached on an A5/{args.a5}-ciphered network")
	sys.exit(0)
