#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Hold and resume a local FR call, then play two DTMF tones through the far handset."""
import sys
import gsmnet_audio
from gsmnet_call import SKIP
from gsmnet_mncc import Controller
from gsmnet_pair import Failure, call, pair_parser, run_pair


def main():
	parser = pair_parser(__doc__, 'gsmnet-services')
	parser.add_argument('--first', choices=('el71', 's75'), default='el71',
	                    help='place this outgoing call first, still require both directions')
	args = parser.parse_args()
	if args.codecs != 'fr':
		parser.error('this media relay supports GSM FR')
	controller = Controller()
	offset = 0

	def connected(caller, receiver):
		nonlocal offset
		caller.press('f1')
		caller.await_line(r'telephony: call outgoing held', timeout=15)
		caller.shot(caller.log.parent, 'held')
		caller.pos = caller.log.stat().st_size
		caller.press('f1')
		caller.await_line(r'telephony: call outgoing active', timeout=15)
		offset = receiver.wav.stat().st_size

	def scenario(phones, folder):
		nonlocal offset
		if args.first == 's75':
			phones = phones[::-1]
		for caller, receiver in (phones, phones[::-1]):
			offset = 0
			digits = ''
			try:
				call(caller, receiver, folder, 3, connected=connected, dtmf='ack')
			finally:
				if offset and receiver.wav.is_file():
					digits = gsmnet_audio.dtmf(receiver.wav, offset, receiver.wav.stat().st_size)
				print(f'{receiver.board} far-end tone pairs {len(digits)} in order {digits == "12"}',
				      flush=True)
				print(f'{caller.board} RTP frames {controller.frames} held {controller.muted} '
				      f'tones {controller.tones}', flush=True)
			if not controller.muted or not controller.tones:
				raise Failure('no media during hold or tone playback')
			if digits != '12':
				raise Failure(f'{receiver.board}: expected two DTMF tones in order in {receiver.wav}')

	try:
		result = run_pair(parser, args, scenario, controller=controller)
	except OSError as error:
		if 'libgsm.so.1' not in str(error):
			raise
		print('skipped: libgsm.so.1 is required for the FR media relay')
		return SKIP
	if result:
		return result
	print('PASS hold, resume and DTMF received on EL71 and S75')
	return 0


if __name__ == '__main__':
	try:
		sys.exit(main())
	except (Failure, OSError, ValueError) as error:
		print(f'FAIL {error}')
		sys.exit(1)
