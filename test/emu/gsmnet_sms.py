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


def verify(phone, peer, text, state, index=0):
	pattern = (rf'sms: id=\d+ state={state} error=0 unread={int(state == 0)} '
	           rf'number=\+?{peer.number} text={re.escape(text)}\r?\n')
	deadline = time.monotonic() + 90
	while time.monotonic() < deadline:
		pos = phone.log.stat().st_size
		check(emu, 'serial', phone.name, '--send', rf'fw89 sms get {index}\r',
		      '--expect', 'sms: (?:get|id=)', '--timeout', '10')
		output = read(phone.log, pos)
		match = re.search(pattern, output)
		if match:
			print(phone.board, match.group().strip(), flush=True)
			return
		if re.search(r'state=3 error=|PANIC|up_assert', output):
			break
		time.sleep(1)
	raise Failure(f'{phone.name} expected {pattern}, see {phone.log}')


def exchange(sender, receiver, text):
	before = delivered()
	print(f'{sender.board} -> {receiver.board}: {text}', flush=True)
	for phone in (sender, receiver):
		phone.pos = phone.log.stat().st_size
	check(emu, 'serial', sender.name, '--send', f'fw89 sms send {receiver.number} {text}\\r',
	      '--expect', 'sms: send 0 id=', '--timeout', '20')
	verify(sender, receiver, text, 2)
	verify(receiver, sender, text, 0)
	for phone in (sender, receiver):
		phone.await_line(r'RR_REL_IND.*sapi 3')
		phone.await_line(r'new state wait for network command -> MM IDLE, normal service|'
		                 r'telephony: registered 001-01 signal [1-9]')
	if delivered() <= before:
		raise Failure('MSC did not confirm mobile-terminated SMS delivery')


def reboot(phone, peer, incoming, outgoing, latest):
	saved = phone.log.with_name('flash.bin')
	restarted = Phone(phone.name + '-reboot', phone.board, phone.number, saved)
	check(emu, 'start', restarted.name, '--device', f'siemens-{phone.board}', '--flash', saved,
	      '--serial', '--sim', 'none')
	try:
		restarted.await_line('telephony: start both 0')
		verify(restarted, peer, incoming, 0, latest)
		verify(restarted, peer, outgoing, 2, 1 - latest)
	finally:
		emu('stop', restarted.name)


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
			phone.start(False, persist=True)
			started.append(phone)
		for phone in phones:
			phone.wake()
			phone.await_line(r'telephony: registered 001-01 signal [1-9]', timeout=420)
			phone.await_line('telephony: summary 30 ', timeout=150)
		exchange(phones[0], phones[1], 'Hello^[]{}~')
		# Give the mobile station time to reacquire the cell and finish packet
		# access after RR release. Use a guest timer, independent of host load.
		s75 = phones[1]
		s75.pos = s75.log.stat().st_size
		check(emu, 'serial', s75.name, '--send', r'fw89 telephony report 8\r',
		      '--expect', 'telephony: report every 8 0', '--timeout', '10')
		s75.await_line('telephony: heap ')
		check(emu, 'serial', s75.name, '--send', r'fw89 telephony report off\r',
		      '--expect', 'telephony: report off 0', '--timeout', '10')
		exchange(phones[1], phones[0], 'Привет')
	finally:
		for phone in started:
			emu('stop', phone.name)
		net('stop')
	reboot(phones[0], phones[1], 'Привет', 'Hello^[]{}~', 0)
	reboot(phones[1], phones[0], 'Hello^[]{}~', 'Привет', 1)
	print('PASS EL71 and S75 exchanged GSM-7 and UCS-2, confirmed by MSC and both stores')
	return 0


if __name__ == '__main__':
	try:
		sys.exit(main())
	except Failure as error:
		print(f'FAIL {error}')
		sys.exit(1)
