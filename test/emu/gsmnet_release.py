#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reject and cancel while ringing, then answer and end with Centre on the same pair."""
import re
import sys

from gsmnet_pair import Failure, call, dial, pair_parser, read, run_pair


def release(caller, receiver, folder, reject):
	action = "reject" if reject else "cancel"
	print(action, flush=True)
	dial(caller, receiver, folder)
	phones = (caller, receiver)
	starts = {p: p.pos for p in phones}
	for phone in phones:
		phone.pos = phone.log.stat().st_size
	(receiver if reject else caller).press("f4")
	for phone in phones:
		# The rejecting phone returns directly to Home. Its peer sees Busy.
		if reject and phone is receiver:
			phone.await_line(r"ui: call 0 cause 0")
		else:
			cause = 17 if reject else 16
			phone.await_line(rf"telephony: call ended \(cause {cause}\)")
			phone.shot(folder, f"{action}-ended")
			phone.press("kp_enter")
		phone.await_line("ui: shown home keys", timeout=15)
		if re.search(r"telephony: call (incoming|outgoing) active|audiod: handset call on",
		             read(phone.log, starts[phone])):
			raise Failure(f"{phone.board}: call unexpectedly connected during {action}")


def scenario(phones, folder):
	release(*phones, folder, reject=True)
	release(*reversed(phones), folder, reject=False)
	call(*phones, folder, seconds=4, centre=True)


if __name__ == "__main__":
	parser = pair_parser(__doc__, "gsmnet-release")
	try:
		result = run_pair(parser, parser.parse_args(), scenario)
	except Failure as error:
		print(f"FAIL {error}")
		sys.exit(1)
	if not result:
		print("PASS reject, cancel, redial, Centre answer and receiver hangup")
	sys.exit(result)
