#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Two FW89 phones exchange a GSM-7 and a Cyrillic text over the local Osmocom network."""

import re
import sys
import time

from gsmnet_call import SIEGSM, emu, read
from gsmnet_pair import Failure, Phone, check, pair_parser, run_pair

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
	parser = pair_parser(__doc__, 'gsmnet-sms')
	args = parser.parse_args()
	saved = []

	def scenario(phones, folder):
		for phone in phones:
			phone.await_line(r'telephony: registered 001-01 signal [1-9]', timeout=420)
			phone.await_line('telephony: summary 30 ', timeout=150)
		exchange(phones[0], phones[1], 'Hello^[]{}~')
		exchange(phones[1], phones[0], 'Привет')
		saved.extend(phones)

	result = run_pair(parser, args, scenario, persist=True)
	if result:
		return result
	reboot(saved[0], saved[1], 'Привет', 'Hello^[]{}~', 0)
	reboot(saved[1], saved[0], 'Hello^[]{}~', 'Привет', 1)
	print('PASS EL71 and S75 exchanged GSM-7 and UCS-2, confirmed by MSC and both stores')
	return 0


if __name__ == '__main__':
	try:
		sys.exit(main())
	except Failure as error:
		print(f'FAIL {error}')
		sys.exit(1)
