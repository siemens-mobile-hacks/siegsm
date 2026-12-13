#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Two FW89 phones exchange a GSM-7 and a Cyrillic text over the local Osmocom network."""

import argparse
import os
import re
import shutil
import sys
import time

from gsmnet_call import SKIP, SIEGSM, emu, net, read
from gsmnet_pair import Failure, Phone, check, flash_for

sys.path.insert(0, str(SIEGSM / 'tools/gsmnet'))
from gsmnet import vty  # noqa: E402


def delivered():
	match = re.search(r'SMS MT\s*:\s*(\d+) delivered', vty('msc', 'show statistics'))
	if not match:
		raise Failure('MSC SMS delivery statistic unavailable')
	return int(match.group(1))


def exchange(sender, receiver, text):
	before = delivered()
	print(f'{sender.board} -> {receiver.board}: {text}', flush=True)
	check(emu, 'serial', sender.name, '--send', f'fw89 sms send {receiver.number} {text}\\r',
	      '--expect', 'sms: send 0 id=', '--timeout', '20')
	deadline = time.monotonic() + 120
	while time.monotonic() < deadline:
		if delivered() > before:
			break
		if any(re.search(r'PANIC|up_assert', read(p.log)) for p in (sender, receiver)):
			raise Failure('guest stopped during SMS transfer')
		time.sleep(1)
	else:
		raise Failure('MSC did not confirm mobile-terminated SMS delivery')
	for phone, state, peer in ((sender, 2, receiver), (receiver, 0, sender)):
		phone.pos = phone.log.stat().st_size
		check(emu, 'serial', phone.name, '--send', r'fw89 sms get 0\r')
		phone.await_line(rf'sms: id=\d+ state={state} error=0 unread={int(state == 0)} '
		                 rf'number=\+?{peer.number} text={re.escape(text)}\r?\n', timeout=15)


def main():
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument('--board', choices=['el71'], default='el71')
	parser.add_argument('--name', default='gsmnet-sms')
	parser.add_argument('--no-build', action='store_true', required=True)
	args = parser.parse_args()
	if not re.fullmatch('[a-zA-Z0-9_-]+', args.name):
		parser.error('invalid instance prefix')
	if not shutil.which('osmo-msc') or not all(os.environ.get(f'FW89_FULLFLASH_{b}') for b in ('EL71', 'S75')):
		print('skipped: requires local Osmocom programs and EL71 + S75 fullflashes')
		return SKIP
	if net('status').returncode == 0:
		raise Failure('run alone, a GSM network is already running')
	phones = [Phone(args.name, b, n, flash_for(b, args.name)) for b, n in [('el71', '1000'), ('s75', '1001')]]
	started = []
	check(net, 'start', '--cells', '2', '--codecs', 'fr')
	try:
		for phone in phones:
			check(net, 'subscriber', phone.imsi)
		for phone in phones:
			phone.start(False)
			started.append(phone)
		for phone in phones:
			phone.wake()
			phone.await_line(r'telephony: registered 001-01 signal [1-9]', timeout=420)
		exchange(phones[0], phones[1], 'Hello^[]{}~')
		exchange(phones[1], phones[0], 'Привет')
	finally:
		for phone in started:
			emu('stop', phone.name)
		net('stop')
	print('PASS EL71 and S75 exchanged GSM-7 and UCS-2, confirmed by MSC and both stores')
	return 0


if __name__ == '__main__':
	try:
		sys.exit(main())
	except Failure as error:
		print(f'FAIL {error}')
		sys.exit(1)
