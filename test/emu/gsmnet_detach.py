#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Each phone leaves the MSC before RF shutdown and registers again without reboot."""
import re
import sys

from gsmnet_call import SIEGSM, emu, read
from gsmnet_pair import Failure, check, pair_parser, run_pair

sys.path.insert(0, str(SIEGSM / "tools/gsmnet"))
from gsmnet import vty  # noqa: E402


def counters():
	stats = vty("msc", "show statistics")
	detach = re.search(r"IMSI Detach Indications\s*:\s*(\d+)", stats)
	update = re.search(r"Location Updating Results\s*:\s*(\d+) completed", stats)
	if not detach or not update:
		raise Failure("MSC mobility counters unavailable")
	return int(detach[1]), int(update[1])


def scenario(phones, folder):
	for phone in phones:
		phone.await_line(r"telephony: registered 001-01 signal [1-9]", timeout=420)
		phone.await_line(r"telephony: summary 30 ", timeout=150)
	for phone in phones:
		detach, update = counters()
		phone.pos = phone.log.stat().st_size
		check(emu, "serial", phone.name, "--send", "fw89 radio off\r",
		      "--expect", "radio: off 0", "--timeout", "45")
		phone.await_line("telephony: radio off")
		log = read(phone.log, phone.pos)
		if "IMSI DETACH INDICATION" not in log or "detach deadline reached" in log:
			raise Failure(f"{phone.board}: incomplete IMSI detach, see {phone.log}")
		if counters()[0] != detach + 1:
			raise Failure(f"{phone.board}: MSC did not receive exactly one IMSI detach")
		phone.pos = phone.log.stat().st_size
		check(emu, "serial", phone.name, "--send", "fw89 radio on\r",
		      "--expect", "radio: on 0", "--timeout", "45")
		phone.await_line("LOCATION UPDATING ACCEPT", timeout=420)
		phone.await_line(r"telephony: registered 001-01 signal [1-9]", timeout=180)
		if counters()[1] <= update:
			raise Failure(f"{phone.board}: MSC did not confirm re-registration")
		print(f"{phone.board}: IMSI detached and registered again", flush=True)


if __name__ == "__main__":
	parser = pair_parser(__doc__, "gsmnet-detach")
	try:
		rc = run_pair(parser, parser.parse_args(), scenario)
	except Failure as exc:
		print(f"FAIL {exc}")
		sys.exit(1)
	if not rc:
		print("PASS EL71 and S75 detached and registered again")
	sys.exit(rc)
