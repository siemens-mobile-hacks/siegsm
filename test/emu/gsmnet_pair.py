#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Two phones using the local Osmocom network, each calling and answering from the keypad.

Run alone with the tools/gsmnet prerequisites of FW89's doc/gsm-test-network.md. Pass two
debug fullflashes, or use --no-build to create them from existing debug builds.
emu.py copies both. The test uses the default virtual SIMs, captures
both displays, checks alerting and connection, sees SACCH progress in guest frames on
both phones, then requires normal clearing on both. Use --microphones with the web QEMU fork to check speech audio too.

  test/emu/gsmnet_pair.py --el71 build/kit/el71/fw89-el71-emu.bin \
      --s75 build/kit/s75/fw89-s75-emu.bin
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

import gsmnet_audio
from gsmnet_call import ROOT, SKIP, emu, net, read

PERIOD = 104  # SACCH on TCH/F, 480 ms
HYPERFRAME = 26 * 51 * 2048


CALL_END = re.compile(r"telephony: call ended [^\r\n]*")


class Failure(Exception):
	pass


def serving_cell(log):
	"""The mux assigns cells in connection order, independent of board order."""
	from gsmnet import cell_values
	sync = re.findall(r"telephony: fbsb (\d+) fn=\d+ result=0\b", log)
	if sync:
		return next((i for i in range(2) if str(cell_values(i)["ARFCN"]) == sync[-1]), None)
	return None


def check(command, *args):
	result = command(*args)
	if result.returncode:
		raise Failure(f"{args[0]} failed: {result.stdout[-240:]}")


class Phone:
	def __init__(self, prefix, board, number, flash):
		self.name = f"{prefix}-{board}"
		self.board = board
		self.number = number
		self.imsi = f"00101000000{number}"
		self.flash = flash
		self.log = ROOT / "build/run" / self.name / "serial.log"
		self.pos = 0
		self.oracle = None
		self.trace = self.log.with_name("trace.log")
		self.wav = self.log.with_name("audio.wav")
		self.microphone = None
		self.recordings = []

	def start(self, trace_audio, persist=False, record=False, trace_rf=False):
		if trace_audio:
			sys.path.insert(0, str(ROOT / "test/emu"))
			import audio_route_test
			self.oracle = audio_route_test.Oracle(self.flash)
		trace = ["--trace-io", "DSP,PMIC", "--trace-time", "--wav"] if trace_audio else ["--wav"] if record else []
		if trace_rf:
			trace += ["--trace-io", "TPU,RF", "--trace-time"]
		if persist:
			trace.append("--rw")
		old_input = os.environ.get("PMB887X_MIC_FILE")
		try:
			if self.microphone:
				gsmnet_audio.microphone(self.microphone, self.board)
				os.environ["PMB887X_MIC_FILE"] = str(self.microphone)
			check(emu, "start", self.name, "--device", f"siemens-{self.board}", "--flash",
			      self.flash, "--serial", "--gsm", "trxmux", "--sim-imsi", self.imsi, *trace)
		finally:
			if old_input is None:
				os.environ.pop("PMB887X_MIC_FILE", None)
			else:
				os.environ["PMB887X_MIC_FILE"] = old_input

	def check_microphone(self, source):
		for start, end in self.recordings:
			try:
				quiet, active = gsmnet_audio.levels(self.wav, start, end, source)
			except (OSError, ValueError) as exc:
				raise Failure(str(exc)) from exc
			print(f"{source} -> {self.board}: {gsmnet_audio.TONES[source]} Hz "
			      f"low {quiet:.2f} high {active:.2f}", flush=True)
			if active < 8 or active < 10 * quiet:
				raise Failure(f"{self.board}: missing or ungated far-end microphone tone")

	def check_audio(self):
		if re.search(r"audio: error -?\d+ source=5 where=3\b", read(self.log, self.pos)):
			raise Failure(f"{self.name}: audio output failed during call release, see {self.log}")
		# FW89's independent interpreter of the script in the disposable flash.
		# Keep its state across calls as on the phone.
		if not self.oracle:
			return
		import audio_route_test as audio
		volume = {"el71": 8, "s75": 12}[self.board]
		selectors = audio.A.parse_sel(["Format=1", f"Volume={volume}"])
		expected = []
		for entry in ("on", "off"):
			expected.extend(self.oracle.request(audio.A.ENTRIES[entry], selectors, 0))
		events = audio.trace_events(self.trace, self.trace_start, self.trace.stat().st_size)
		ok, lines = audio.A.compare(audio.script_events(expected), events)
		counts = ", ".join(line for line in lines if line.startswith(("dsp:", "pmic:")))
		if not ok:
			raise Failure(f"{self.board}: unexpected handset commands ({counts})")
		print(f"{self.board}: handset {counts}", flush=True)

	def await_line(self, pattern, timeout=90, *, caller=None):
		deadline = time.monotonic() + timeout
		while time.monotonic() < deadline:
			text = read(self.log, self.pos)
			match = re.search(pattern, text)
			if "telephony: call" in pattern:
				ended = CALL_END.search(text)
				if ended and (not match or ended.start() < match.start()):
					raise Failure(f"{self.name}: {ended.group()} while waiting for {pattern}, see {self.log}")
			if match:
				print(self.board, match.group().strip(), flush=True)
				return match
			if caller:
				ended = CALL_END.search(read(caller.log, caller.pos))
				if ended:
					raise Failure(f"{caller.board}: {ended.group()} before {self.board} rang")
			if "call outgoing dialing" in pattern and "telephony: dial refused" in text:
				raise Failure(f"{self.board}: dial refused, see {self.log}")
			if re.search(r"PANIC|up_assert", text):
				break
			time.sleep(0.2)
		raise Failure(f"{self.name}: expected {pattern}, see {self.log}")

	def wake(self):
		self.await_line("telephony: start both 0")
		check(emu, "serial", self.name, "--send", r"fw89 test-cfg hold=1 noanim=1 trace=1\r",
		      "--expect", "test-cfg: OK", "--timeout", "20")

	def press(self, *keys):
		check(emu, "key", self.name, *keys)

	def shot(self, folder, label):
		check(emu, "shot", self.name, folder / f"{self.board}-{label}.png")


def sustain(phones, seconds):
	# Measure a live link with decoded downlink frames, independent of host load.
	deadline = time.monotonic() + max(60, seconds * 8)
	minimum = (seconds * 1000 + 479) // 480 * PERIOD
	start = [p.log.stat().st_size for p in phones]
	while time.monotonic() < deadline:
		elapsed = []
		for phone, offset in zip(phones, start):
			text = read(phone.log, offset)
			if re.search(r"telephony: (?:call ended|tch end)|PANIC|up_assert", text):
				raise Failure(f"{phone.board}: call dropped before End")
			frames = [int(fn) for fn in re.findall(r"tch dl sacch fn (\d+) crc 0:", text)]
			elapsed.append((frames[-1] - frames[0]) % HYPERFRAME if frames else 0)
		if min(elapsed) >= minimum:
			scope = " on both phones" if len(phones) == 2 else ""
			print(f"active for {min(elapsed)} GSM frames{scope}", flush=True)
			return
		time.sleep(0.2)
	raise Failure("no sustained downlink on all participating traffic channels")


def reserve_first_subslot():
	# Dynamic slots do not have an addressable TCH/H until allocated.
	for bts in (0, 1):
		show = ("vty", "bsc", f"show lchan summary {bts} 0 2 0")
		if "State ESTABLISHED" in net(*show).stdout:
			continue
		result = net("vty", "bsc", f"bts {bts} trx 0 timeslot 2 sub-slot 0 activate hr")
		if result.returncode or "activating lchan" not in result.stdout:
			raise Failure(f"BTS {bts} cannot reserve subslot 0: {result.stdout}")
		deadline = time.monotonic() + 10
		while "State ESTABLISHED" not in net(*show).stdout:
			if time.monotonic() > deadline:
				raise Failure(f"BTS {bts} did not activate TCH/H subslot 0")
			time.sleep(0.1)


def registered(text):
	events = re.findall(r"telephony: (\w+) [^\r\n]*? signal (\d+)", text)
	return bool(events and events[-1][0] == "registered" and int(events[-1][1]) > 0)


def vlr_problem(phone, text):
	# A handset can accept its TMSI but lose the link before the MSC
	# receives REALLOCATION COMPLETE. Do not dump authentication data.
	fields = dict(re.findall(r"(?m)^[ \t]*([^:\r\n]+):[ \t]*([^\r\n]*)", text))
	if fields.get("IMSI") != phone.imsi or fields.get("MSISDN") != phone.number:
		return "missing subscriber or wrong number"
	if "New TMSI" in fields:
		return "TMSI reallocation pending"
	for key, value in (("IMSI detached", "false"), ("Location conf. in HLR", "true"),
	                   ("Conf. by radio contact", "true")):
		if fields.get(key) != value:
			return f"{key} is not {value}"
	return None


def await_service(phones, timeout):
	deadline = time.monotonic() + timeout
	previous = {}
	while True:
		problems = []
		for phone in phones:
			text = read(phone.log)
			if re.search(r"PANIC|up_assert", text):
				raise Failure(f"{phone.name}: crash during registration")
			reason = "no current handset registration"
			if registered(text):
				result = net("vty", "msc", "show subscriber imsi", phone.imsi)
				if result.returncode:
					raise Failure(f"{phone.name}: MSC subscriber query failed")
				reason = vlr_problem(phone, result.stdout)
			if reason:
				problems.append(f"{phone.name}: {reason}")
			if phone.name not in previous or previous[phone.name] != reason:
				print(f"{phone.name}: {reason or 'registered with MSC'}", flush=True)
				previous[phone.name] = reason
		if not problems:
			return
		if time.monotonic() >= deadline:
			raise Failure(", ".join(problems) + " before dial")
		time.sleep(1)


def dial(caller, receiver, folder):
	print(f"{caller.board} -> {receiver.board}", flush=True)
	phones = (caller, receiver)
	await_service(phones, 420)
	if caller.hr_subslot == 1:
		reserve_first_subslot()
	caller.press(*receiver.number)
	caller.shot(folder, "dial")
	await_service(phones, 90)
	for phone in phones:
		phone.pos = phone.log.stat().st_size
	caller.press("f3")
	caller.await_line(f"telephony: call outgoing dialing {receiver.number}")
	receiver.await_line(f"telephony: call incoming incoming {caller.number}", caller=caller)
	caller.await_line(f"telephony: call outgoing alerting {receiver.number}")
	receiver.shot(folder, "ringing")


def call(caller, receiver, folder, seconds, *, centre=False, dtmf=False, connected=None):
	dial(caller, receiver, folder)
	phones = (caller, receiver)
	for phone in phones:
		if phone.oracle:
			phone.trace_start = phone.trace.stat().st_size
	receiver.press("kp_enter" if centre else "f3")
	caller.await_line(f"telephony: call outgoing active {receiver.number}")
	receiver.await_line(f"telephony: call incoming active {caller.number}")
	for phone in phones:
		phone.await_line(r"audiod: handset call on 0", timeout=15)
		phone.await_line(rf"telephony: tch tn [0-7] tsc [0-7] tch_mode {phone.speech_mode}\b", timeout=15)
		phone.shot(folder, f"active-{caller.number}")
	if caller.hr_subslot is not None:
		channels = net("vty", "bsc", "show lchan")
		(folder / f"active-{caller.number}-lchan.log").write_text(channels.stdout)
		if channels.returncode:
			raise Failure("cannot read the BSC channels")
		for phone in phones:
			match = phone.await_line(r"telephony: tch/h tn ([0-7]) sub ([01])")
			tn, sub = match.groups()
			if int(sub) != phone.hr_subslot:
				raise Failure(f"{phone.board}: expected HR subslot {phone.hr_subslot}, got {sub}")
			if not any(f"Timeslot {tn}, Lchan {sub}: Type TCH_H" in item and
			           "State: ESTABLISHED" in item and f"IMSI: {phone.imsi}" in item
			           for item in re.split(r"(?m)^BTS ", channels.stdout)):
				raise Failure(f"{phone.board}: missing BSC TCH/H TN{tn} subchannel {sub}")
	if connected:
		connected(caller, receiver)
	if dtmf:
		caller.pos = caller.log.stat().st_size
		caller.press("1", "2")
		# The internal MSC handler rejects DTMF. A supporting handler must
		# acknowledge both START and STOP. Require the selected sequence exactly.
		expected = ["rejected"] * 2 if dtmf == "reject" else ["start", "stop"] * 2
		deadline = time.monotonic() + 30
		while True:
			log = read(caller.log, caller.pos)
			events = re.findall(r"telephony: dtmf (start|stop|rejected)", log)
			ended = CALL_END.search(log)
			if ended:
				raise Failure(f"{caller.name}: {ended.group()} during DTMF, got {events}")
			if events == expected:
				print(f"{caller.board}: DTMF {events}", flush=True)
				break
			if (events != expected[:len(events)] or time.monotonic() > deadline or
			        "PANIC" in log):
				raise Failure(f"{caller.name}: expected DTMF {expected}, got {events}")
			time.sleep(0.2)
	starts = {p: p.wav.stat().st_size for p in phones if p.microphone}
	sustain(phones, seconds)
	for phone, start in starts.items():
		phone.recordings.append((start, phone.wav.stat().st_size))
	for phone in phones:
		phone.shot(folder, f"connected-{caller.number}")
	for phone in phones:
		end = phone.log.stat().st_size
		if re.search(r"telephony: (?:call ended|tch end)", read(phone.log, phone.pos)):
			raise Failure(f"{phone.board}: call dropped before End")
		phone.pos = end
	if centre:
		receiver.press("kp_enter")
	else:
		caller.press("f4")
	for phone in phones:
		phone.await_line(r"telephony: call ended \(cause 16\)")
		end = phone.await_line(r"telephony: tch end facch=\d+/\d+ sacch=\d+/\d+ bad=(\d+)\b")
		if int(end.group(1)):
			raise Failure(f"{phone.name}: {end.group(1)} failed FACCH decodes, see {phone.log}")
		phone.await_line(r"audiod: handset call off 0", timeout=15)
		phone.shot(folder, f"ended-{caller.number}")
		phone.press("kp_enter")
		phone.await_line("ui: shown home keys", timeout=15)
		phone.check_audio()


def flash_for(board, name):
	flash = ROOT / "build/run" / f"{name}-{board}-flash" / "flash.bin"
	flash.parent.mkdir(parents=True, exist_ok=True)
	cmd = [sys.executable, "tools/fw89.py", "flash", "--board", board, "--debug",
	       "--no-samples", "--out", str(flash)]
	if subprocess.run(cmd, cwd=ROOT).returncode:
		raise Failure(f"{board}: could not prepare a disposable flash")
	return flash


def pair_parser(description, name):
	parser = argparse.ArgumentParser(description=description)
	parser.add_argument("--el71", type=Path)
	parser.add_argument("--s75", type=Path)
	parser.add_argument("--name", default=name)
	parser.add_argument("--board", choices=["el71", "e71", "c81", "s68"], default="el71",
	                    help="first phone to pair with S75 for --no-build")
	parser.add_argument("--no-build", action="store_true", help="use existing debug builds")
	parser.add_argument("--trace-rf", action="store_true", help="record the first phone's TPU and RF writes")
	parser.add_argument("--trace-meas", action="store_true", help="log BSC measurement reports")
	parser.add_argument("--trace-pcu", action="store_true", help="log PCU allocation decisions")
	parser.add_argument("--hr-subslot", type=int, choices=(0, 1), help="require a specific TCH/H subchannel")
	parser.add_argument("--codecs", choices=("fr", "efr,fr", "hr"), default="fr")
	parser.add_argument("--a5", choices=("0", "1", "3"), default="0",
	                    help="the network's A5 algorithms (1 or 3: the MSC then requires authentication)")
	return parser


def run_pair(parser, args, scenario, *, trace_audio=False, microphones=False, persist=False, two_phase=False, controller=None):
	if args.trace_rf and trace_audio:
		parser.error("choose either RF or audio tracing")
	if args.board != "el71" and (not args.no_build or trace_audio or microphones):
		parser.error(f"{args.board.upper()} requires --no-build and has no audio fixture")
	if (args.el71 or args.s75) and (args.no_build or not args.el71 or not args.s75):
		parser.error("use --no-build or supply both --el71 and --s75")
	if not args.no_build and not args.el71:
		parser.error("supply both debug fullflashes or --no-build")
	if not shutil.which("osmo-msc"):
		print("skipped: no Osmocom network programs")
		return SKIP
	if not re.fullmatch("[a-zA-Z0-9_-]+", args.name):
		parser.error("invalid instance prefix")
	if args.no_build:
		if not all(os.environ.get(f"FW89_FULLFLASH_{b}") for b in (args.board.upper(), "S75")):
			print(f"skipped: both {args.board.upper()} and S75 fullflashes required")
			return SKIP
		first = flash_for(args.board, args.name)
		args.s75 = flash_for("s75", args.name)
	else:
		first = args.el71
	if not first.is_file() or not args.s75.is_file():
		parser.error("supply both debug fullflashes")
	if net("status").returncode == 0:
		raise Failure("run alone, a GSM network is already running")
	phones = (Phone(args.name, args.board, "1000", first.resolve()),
	          Phone(args.name, "s75", "1001", args.s75.resolve()))
	started = []
	# With --a5 1 or 3 the MSC requires authentication, so the subscribers get their Ki
	# from the loop below, before any phone starts (FW89's doc/gsm-test-network.md).
	codecs = getattr(args, "codecs", "fr")
	subslot = getattr(args, "hr_subslot", None)
	if subslot is not None and codecs != "hr":
		parser.error("--hr-subslot requires --codecs hr")
	for phone in phones:
		phone.hr_subslot = (subslot or 0) if codecs == "hr" else None
		phone.speech_mode = 33 if codecs == "efr,fr" else 1
	start_args = ["start", "--cells", "2", "--codecs", codecs]
	if getattr(args, "a5", "0") != "0":
		start_args += ["--a5", args.a5]
	if getattr(args, "cbch_combined", False):
		start_args.append("--cbch-combined")
	elif getattr(args, "sdcch8", None):
		start_args += ["--cbch-tn", str(args.sdcch8)]
	if getattr(args, "unreserved", False):
		start_args.append("--cbch-unreserved")
	if subslot == 1:
		start_args.append("--fixed-hr")
	if controller:
		start_args.append("--mncc")
	if args.trace_meas:
		start_args.append("--trace-meas")
	if two_phase:
		start_args.append("--two-phase")
	if two_phase or args.trace_pcu:
		start_args.append("--trace-pcu")
	check(net, *start_args)
	controlled = False
	try:
		folder = ROOT / "build/gsmnet/logs"
		if controller:
			controller.start(folder.parent)
			controlled = True
		for phone in phones:
			check(net, "subscriber", phone.imsi)
		for phone in phones:
			if microphones:
				phone.microphone = folder / f"{phone.board}-mic.pcm"
			phone.start(trace_audio, persist=persist, record=controlled,
			            trace_rf=args.trace_rf and phone is phones[0])
			started.append(phone)
		for phone in phones:
			phone.wake()
		scenario(phones, folder)
		if re.search(r"Assignment failed|TCH_[FH]\) CONNECTION FAIL", read(folder / "bsc.log")):
			raise Failure("the BSC reported a traffic-channel failure")
	finally:
		for phone in started:
			emu("stop", phone.name)
		try:
			if controlled:
				controller.close()
		finally:
			net("stop")
	if microphones:
		for phone, peer in zip(phones, reversed(phones)):
			phone.check_microphone(peer.board)
	return 0


def main():
	parser = pair_parser(__doc__.splitlines()[0], "gsmnet-pair")
	parser.add_argument("--dtmf", choices=("ack", "reject"), help="require this network response for two tones per call")
	parser.add_argument("--trace-audio", action="store_true", help="compare handset DSP and PMIC routing and record WAV")
	parser.add_argument("--microphones", action="store_true",
	                    help="use web QEMU MIC, trace handset routing and verify far-end tones (minimum 8 s)")
	parser.add_argument("--seconds", type=int, default=5, help="minimum connected guest seconds per call")
	args = parser.parse_args()
	if not 1 <= args.seconds <= 600:
		parser.error("use 1 to 600 seconds")
	if args.microphones:
		args.trace_audio = True
		args.seconds = max(8, args.seconds)

	def both_ways(phones, folder):
		call(phones[0], phones[1], folder, args.seconds, dtmf=args.dtmf)
		call(phones[1], phones[0], folder, args.seconds, dtmf=args.dtmf)

	result = run_pair(parser, args, both_ways, trace_audio=args.trace_audio, microphones=args.microphones)
	if result:
		return result
	print(f"PASS {args.board.upper()} and S75 dialled, answered, stayed connected and cleared in both directions")
	return 0


if __name__ == "__main__":
	try:
		sys.exit(main())
	except Failure as error:
		print(f"FAIL {error}")
		sys.exit(1)
