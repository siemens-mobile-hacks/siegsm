#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Two FW89 phones exchange a GSM-7 and a Cyrillic text over the local Osmocom network."""

from contextlib import closing
import re
import sqlite3
import sys
import time

from gsmnet_call import ROOT, SIEGSM, emu, read
from gsmnet_pair import Failure, Phone, call, check, pair_parser, run_pair

sys.path.insert(0, str(SIEGSM / 'tools/gsmnet'))
from gsmnet import BTS, vty  # noqa: E402


def delivered():
	match = re.search(r'SMS MT\s*:\s*(\d+) delivered', vty('msc', 'show statistics'))
	if not match:
		raise Failure('MSC SMS delivery statistic unavailable')
	return int(match.group(1))


# MT can return directly from an active MM connection. Only count an
# idle indication following this link release, never a pre-send registration.
SMS_RELEASE = (r'RR_REL_IND[^\n]*sapi 3\b'
               r'(?![\s\S]*?RR_(?:EST|REL)_IND[^\n]*sapi 3\b)'
               r'(?=[\s\S]*?(?:'
               r'new state (?:wait for network command|MM connection active) -> MM IDLE, normal service'
               r'|telephony: registered 001-01 signal [1-9]))')

NAME = 'FWTEST'
SMS_DB = ROOT / 'build/gsmnet/sms.db'


def watermark():
	with closing(sqlite3.connect(f'{SMS_DB.as_uri()}?mode=ro', uri=True)) as conn:
		return conn.execute('SELECT COALESCE(MAX(id), 0) FROM SMS').fetchone()[0]


def acknowledged(after, source, destination, parts, timeout=30):
	# The MSC MT counter can advance on an attempted delivery. Require the
	# original SMS rows to have reached the database's sent transition too.
	deadline = time.monotonic() + timeout
	with closing(sqlite3.connect(f'{SMS_DB.as_uri()}?mode=ro', uri=True)) as conn:
		while True:
			rows = conn.execute('SELECT id, sent, status_rep_req, msg_ref FROM SMS '
			                    'WHERE id > ? AND src_addr=? AND dest_addr=? AND is_report=0 '
			                    'ORDER BY id', (after, source, destination)).fetchall()
			if len(rows) == parts and all(row[1] for row in rows):
				return rows
			if len(rows) > parts or time.monotonic() >= deadline:
				raise Failure(f'MSC expected {parts} acknowledged SMS, got id/sent '
				              f'{[(row[0], row[1]) for row in rows]}')
			time.sleep(0.5)


def named_exchange(phone, text):
	# The MSC counter can advance before the RP acknowledgement arrives.
	sys.path.insert(0, str(BTS / 'services'))
	from osmocom import Smpp, SMPP_SUBMIT_SM, cstring

	before = delivered()
	after = watermark()
	payload = text.encode('utf-16-be')
	# SMPP source TON 5 (alphanumeric), destination international ISDN, DCS UCS-2.
	body = (bytes([0, 5, 0]) + cstring(NAME) + bytes([1, 1]) + cstring(phone.number) +
	        bytes([0, 0, 0, 0, 0, 0, 0, 8, 0, len(payload)]) + payload)
	client = Smpp()
	try:
		client.request(SMPP_SUBMIT_SM, body)
	finally:
		client.close()
	verify(phone, NAME, text, 0)
	acknowledged(after, NAME, phone.number, 1)
	deadline = time.monotonic() + 30
	while delivered() <= before:
		if time.monotonic() >= deadline:
			raise Failure('MSC MT counter did not advance for named SMS')
		time.sleep(1)


def verify(phone, peer, text, state, index=0):
	address = NAME if peer == NAME else rf'\+?{peer.number}'
	pattern = (rf'sms: id=\d+ state={state} error=0 unread={int(state in (0, 4))} '
	           rf'number={address} text={re.escape(text)}\r?\n')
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


def exchange(sender, receiver, text, parts, *, in_call=False):
	before = delivered()
	after = watermark()
	print(f'{sender.board} -> {receiver.board}: {text}', flush=True)
	if not in_call:
		for phone in (sender, receiver):
			phone.pos = phone.log.stat().st_size
	command = 'send2' if parts == 2 else 'send'
	check(emu, 'serial', sender.name, '--send', f'fw89 sms {command} {receiver.number} {text}\\r',
	      '--expect', 'sms: send 0 id=', '--timeout', '20')
	verify(sender, receiver, text, 2)
	verify(receiver, sender, text, 0)
	if in_call:
		# A TCH can keep its SAPI 3 link after the text. Wait for RP-ACK at the MSC.
		deadline = time.monotonic() + 30
		while delivered() - before < parts and time.monotonic() < deadline:
			time.sleep(0.5)
	acknowledged(after, sender.number, receiver.number, parts)
	if not in_call:
		# The MSC may retry on a second link after the first one was
		# released. Wait for that delivery to finish before reversing roles.
		for phone in (sender, receiver):
			phone.await_line(SMS_RELEASE)
	if delivered() - before < parts:
		raise Failure('MSC did not confirm mobile-terminated SMS delivery')


def report_exchange(sender, receiver, text):
	before = delivered()
	after = watermark()
	check(emu, 'serial', sender.name, '--send', f'fw89 sms send-report {receiver.number} {text}\\r',
	      '--expect', 'sms: send 0 id=', '--timeout', '20')
	verify(receiver, sender, text, 0)
	_, _, requested, reference = acknowledged(after, sender.number, receiver.number, 1)[0]
	if requested != 1:
		raise Failure('MSC did not record the report request')
	report = f'TP-MR {reference}  TP-ST 00'
	print('MSC accepted report request', reference, flush=True)
	verify(sender, receiver, report, 4)
	verify(sender, receiver, text, 2, 1)
	if delivered() <= before:
		raise Failure('MSC did not confirm delivery')
	return report


def reboot(phone, peer, incoming, outgoing, latest, incoming_state=0):
	saved = phone.log.with_name('flash.bin')
	restarted = Phone(phone.name + '-reboot', phone.board, phone.number, saved)
	check(emu, 'start', restarted.name, '--device', f'siemens-{phone.board}', '--flash', saved,
	      '--serial', '--sim', 'none')
	try:
		restarted.await_line('telephony: start both 0')
		verify(restarted, peer, incoming, incoming_state, latest)
		if outgoing is not None:
			verify(restarted, peer, outgoing, 2, 1 - latest)
	finally:
		emu('stop', restarted.name)


def main():
	parser = pair_parser(__doc__, 'gsmnet-sms')
	options = parser.add_mutually_exclusive_group()
	options.add_argument('--in-call', action='store_true', help='send both texts while talking')
	options.add_argument('--named', action='store_true', help='receive from an alphanumeric sender')
	options.add_argument('--report', action='store_true', help='require a delivery report and reboot')
	options.add_argument('--multipart', action='store_true', help='send two segments per text')
	args = parser.parse_args()
	parts = 2 if args.multipart else 1
	# Leave one septet before the boundary so the escape pair must move together.
	latin = ('A' * 146 if args.multipart else '') + 'Hello^[]{}~'
	cyrillic = 'Привет' * (12 if args.multipart else 1)
	saved = []
	reports = []

	def connected(caller, receiver):
		exchange(caller, receiver, latin, 1, in_call=True)
		exchange(receiver, caller, cyrillic, 1, in_call=True)

	def scenario(phones, folder):
		for phone in phones:
			phone.await_line(r'telephony: registered 001-01 signal [1-9]', timeout=420)
			phone.await_line('telephony: summary 30 ', timeout=150)
		if args.in_call:
			call(phones[0], phones[1], folder, 5, connected=connected)
		elif args.named:
			for phone in phones:
				named_exchange(phone, cyrillic)
		elif args.report:
			reports.append(report_exchange(phones[0], phones[1], latin))
		else:
			exchange(phones[0], phones[1], latin, parts)
			exchange(phones[1], phones[0], cyrillic, parts)
		saved.extend(phones)

	result = run_pair(parser, args, scenario, persist=True)
	if result:
		return result
	if args.named:
		for phone in saved:
			reboot(phone, NAME, cyrillic, None, 0)
		print(f'PASS named sender and UCS-2 text survived reboot on {args.board.upper()} and S75')
		return 0
	if args.report:
		reboot(saved[0], saved[1], reports[0], latin, 0, 4)
		print('PASS delivery report matched MSC reference and survived reboot')
		return 0
	reboot(saved[0], saved[1], cyrillic, latin, 0)
	reboot(saved[1], saved[0], latin, cyrillic, 1)
	print(f'PASS {args.board.upper()} and S75 exchanged GSM-7 and UCS-2, confirmed by MSC and both stores')
	return 0


if __name__ == '__main__':
	try:
		sys.exit(main())
	except Failure as error:
		print(f'FAIL {error}')
		sys.exit(1)
