#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Telephony acceptance run: the Osmocom upper stack on platform/gsm-l1, in every image (D66),
registers on the emulator's built-in cell, on each board whose fullflash is named.

Boots the debug image (tools/fw89.py run --debug; the stack is the mobile app with the modem
app's GPRS stack, D64) with the configuration it writes itself on its first start ("sim reader":
the emulator's virtual SIM card, read through hal/sim and platform/sim, IMSI 001010000001000) and
lets it run --seconds. Checks the serial log:
  - "telephony: l1 start 0": the layer booted;
  - layer23 found and read the cell: the last telephony report's "fbsb=" and "ccch_mode="
    counters are at least 1 (a cell found, SYSTEM INFORMATION 3 decoded and its CCCH mode set);
  - a dedicated channel was established and data crossed it: the report's "dm_est=", "data="
    and "dm_rel=" counters are at least 1;
  - the card was read: "received IMSI" and "Done reading SIM card";
  - the location update was accepted: "Updating LOCI on SIM" (layer23 stores the location
    on the card after LOCATION UPDATING ACCEPT) and "LOCATION UPDATING ACCEPT";
  - no "Requesting channel failed" (the RR gave up on a RACH) and no assertion or panic.
Then the PIN (doc/ui/README.md, "SIM PIN"): the same flash is booted with the emulator's virtual
SIM locked ("--sim-pin1 1234"); the Enter PIN dialog must come up ("telephony: pin required"),
a wrong PIN must be refused ("telephony: pin wrong"), the keys 1 2 3 4 and OK must unlock the
card ("telephony: pin ok") and the registration must follow ("telephony: registered").
Then GSM service and GPRS in one boot, each step after the one before: the location update with
the SIM's number ("Updating LOCI", "telephony: registered ... number"), the GPRS attach and the
PDP context ("Attach success", "Rx SM Activate PDP Context Accept", the TUN with an address), a
page by address over GPRS from a server of the test on the host ("agave: response
200", port 18099 on the EL71, 18098 on the S75, 18096 on the E71), a call ("telephony: call
outgoing dialing 1000": the network assigns it a dedicated channel, RR_EST_CNF and CM SERVICE
REQUEST, and the built-in cell rejects it), the page again over GPRS after the call, and About
with the SIM's number (test/emu/<board>/goldens/telephony-about.png). The cell's GSMTAP copy of
the uplink SDCCH gives the classmarks, decoded with pycrate: Classmark 1 of the LOCATION UPDATING
REQUEST and Classmark 2 of the CM SERVICE REQUEST must offer A5/1 and neither A5/2 nor A5/3
(third_party/osmocom/patches/mobile-no-a5-2.patch). The built-in cell takes no
calls to a traffic channel, so the assignment of one needs the Osmocom network
(test/emu/gsmnet_call.py).
A boot that may not transmit ("telephony: transmit refused (...)" or "off" at start, uidemo.transmits;
damaged calibration, D38) is checked receive only instead: the layer,
the cell found and SYSTEM INFORMATION 3 read, the SIM read, the refusal printed once, the cell
camped on ("telephony: unregistered <operator> signal <n>"), no RACH, dedicated channel or data
request taken by layer 1, no registration; the PIN pass the same after the PIN; the one-boot pass
no uplink burst on the air (the GSMTAP copy, RACH included) during the receive-only session, then About.
The instances are stopped; the serial logs are
build/run/<name>/serial.log, build/run/<name>-pin/serial.log and build/run/<name>-both/serial.log.

  test/emu/telephony.py [--board el71|e71|s75|s68|c81 ...] [--name PREFIX] [--seconds S] [--no-build]
                        [--both] [--update-goldens]

--both runs only the last pass (GSM service and GPRS in one boot).

Needs the Osmocom sources (tools/telephony/fetch_osmocom.py, build/osmocom-src) and
FW89_FULLFLASH_<BOARD>; exits 77 ("skip") when either is missing.
"""
import argparse
import os
import re
import socket
import subprocess
import sys
import threading
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from siegsm_paths import ROOT  # noqa: E402
SKIP = 77
sys.path.insert(0, str(ROOT / "test/emu"))
from uidemo import CAMPED, TRANSMIT, transmits  # noqa: E402
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def strip(text):
	return ANSI.sub("", text.replace("\0", ""))


class Uplink(threading.Thread):
	"""The layer 3 messages the built-in cell decodes on the uplink SDCCH (its --gsm-gsmtap copy),
	on a loopback address of the instance's own."""

	def __init__(self, name):
		super().__init__(daemon=True)
		h = zlib.crc32(name.encode())
		self.host = f"127.89.{1 + h % 250}.{1 + (h >> 8) % 250}"
		self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
		self.sock.bind((self.host, 4729))
		self.sock.settimeout(0.5)
		self.l3 = []
		self.uplink = self.downlink = 0  # every burst the cell copied, RACH included
		self.running = True
		self.start()

	def run(self):
		while self.running:
			try:
				d = self.sock.recv(512)
			except socket.timeout:
				continue
			if len(d) < 16 or d[0] != 2:
				continue
			if d[4] & 0x40:
				self.uplink += 1
			else:
				self.downlink += 1
			# GSMTAP v2: the ARFCN's uplink flag, sub-type SDCCH/4 without the ACCH flag; then the
			# LAPDm frame: address, control, length indicator, the information field.
			if not d[4] & 0x40 or d[12] != 0x07:
				continue
			frame = d[d[1] * 4:]
			if len(frame) >= 3 and frame[2] >> 2:
				self.l3.append(bytes(frame[3:3 + (frame[2] >> 2)]))

	def stop(self):
		self.running = False
		self.join(2)
		self.sock.close()


def check_classmarks(board, l3s):
	"""The A5 algorithms the classmarks offer (TS 24.008 10.5.1.5, 10.5.1.6): Classmark 1 of the
	LOCATION UPDATING REQUEST and Classmark 2 of the CM SERVICE REQUEST, decoded with pycrate. A5/1
	only: 3GPP TS 43.020 says an MS shall not support A5/2, and layer 1's A5/3 is not verified."""
	from pycrate_mobile.TS24008_IE import MSCm1, MSCm2

	failures = []
	cm1 = next((m[8:9] for m in l3s if len(m) > 8 and m[0] & 0x0F == 5 and m[1] & 0x3F == 0x08), None)
	cm2 = next((m[4:4 + m[3]] for m in l3s if len(m) > 6 and m[0] & 0x0F == 5 and m[1] & 0x3F == 0x24),
	           None)
	if cm1 is None:
		failures.append("air: no LOCATION UPDATING REQUEST on the uplink SDCCH")
	else:
		ie = MSCm1()
		ie.from_bytes(cm1)
		a5_1 = not ie["NoA51"].get_val()
		print(f"{board}: classmark 1 {cm1.hex()}: A5/1 {'yes' if a5_1 else 'no'}")
		if not a5_1:
			failures.append(f"classmark 1 {cm1.hex()}: no A5/1")
	if cm2 is None:
		failures.append("air: no CM SERVICE REQUEST on the uplink SDCCH")
	else:
		ie = MSCm2()
		ie.from_bytes(cm2)
		a5 = (not ie["NoA51"].get_val(), bool(ie["A52"].get_val()), bool(ie["A53"].get_val()))
		print(f"{board}: classmark 2 {cm2.hex()}: " +
		      ", ".join(f"A5/{i + 1} {'yes' if v else 'no'}" for i, v in enumerate(a5)))
		if a5 != (True, False, False):
			failures.append(f"classmark 2 {cm2.hex()}: A5/1, A5/2, A5/3 = {a5}, expected A5/1 only")
	return failures


def receive_only(log):
	"""What a boot that may not transmit (uidemo.transmits) must show in its serial log (one
	boot's): one "telephony: transmit refused (...)" (or "off"), the cell camped on, and no
	registration."""
	failures = []
	said = TRANSMIT.findall(log.encode())
	if len(said) != 1:
		failures.append(f"'telephony: transmit ...' printed {len(said)} times, not once")
	if "telephony: l1 receive only: request 4 refused" in log:  # GSM_L1_RACH_REQ
		failures.append("RACH attempted in receive-only mode")
	if not CAMPED.search(log.encode()):
		failures.append("no cell camped on ('telephony: unregistered <operator> signal <n>')")
	if re.search(r"Updating LOCI|LOCATION UPDATING ACCEPT|telephony: (registered|roaming) ", log):
		failures.append("registered without transmitting")
	return failures


def check(log, serial):
	"""The failures and the summary line of one board's run: log is its serial log and its
	output, serial the serial log alone. A boot that may not transmit is checked up to the cell
	and the SIM, and for staying off the air (receive_only)."""
	failures = []
	tx = transmits(log.encode()) is not False
	if "telephony: l1 start 0" not in log:
		failures.append("the layer did not start")
	# The serial log's last report is the one asked for at the end; the run's output before it
	# can hold earlier ones (the service logs the report by itself after an event, such as a
	# transmitter refused at the start).
	pattern = r"^telephony: l1 requests (.*) \| indications (.*)$"
	reports = re.findall(pattern, serial, re.M) or re.findall(pattern, log, re.M)
	if not reports:
		failures.append("no telephony: l1 requests report")
	else:
		reqs = dict(p.split("=") for p in reports[-1][0].split())
		needed = ("fbsb", "ccch_mode") + (("dm_est", "data", "dm_rel") if tx else ())
		for key, what in (("fbsb", "no cell search (FBSB) reached the layer"),
		                  ("ccch_mode", "no CCCH mode set: SYSTEM INFORMATION 3 not read"),
		                  ("dm_est", "no dedicated channel was established"),
		                  ("data", "no data crossed the dedicated channel"),
		                  ("dm_rel", "the dedicated channel was never released")):
			if key in needed and int(reqs.get(key, 0)) < 1:
				failures.append(what)
		if not tx:
			for key in ("rach", "dm_est", "data"):
				if int(reqs.get(key, 0)):
					failures.append(f"receive only, yet layer 1 took {key}={reqs[key]}")
	if "received IMSI" not in log or "Done reading SIM card" not in log:
		failures.append("the SIM card was not read")
	if not tx:
		failures += receive_only(serial)
		if re.search(r"assert|panic|stack overflow|Data abort|Prefetch abort", log):
			failures.append("a crash line in the log")
		said = TRANSMIT.search(log.encode())
		return failures, f"receive only ({said.group(1).decode() if said else '?'}), " + \
			("camped" if CAMPED.search(log.encode()) else "not camped")
	if "Updating LOCI on SIM" not in log:
		failures.append("no location update accepted (Updating LOCI missing)")
	if "Requesting channel failed" in log:
		failures.append("the RR gave up on a RACH (Requesting channel failed)")
	if re.search(r"assert|panic|stack overflow|Data abort|Prefetch abort", log):
		failures.append("a crash line in the log")
	lu = re.search(r"LOCATION UPDATING ACCEPT.*$", log, re.M)
	summary = "registered" if "Updating LOCI" in log else "not registered"
	if lu:
		summary += f" ({lu.group(0)[:60]})"
	return failures, summary


def emu(*args):
	return subprocess.run([sys.executable, str(ROOT / "tools/emu/emu.py"), *map(str, args)], cwd=ROOT,
	                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
	                      errors="replace")


def pin_pass(board, name, flash):
	"""The PIN dialog on the registration pass's flash: the keys unlock the card."""
	inst = f"{name}-pin"
	failures = []
	emu("start", inst, "--device", f"siemens-{board}", "--flash", str(flash), "--serial",
	    "--sim-pin1", "1234")
	try:
		if emu("wait", inst, "--serial", r"telephony: pin required", "--timeout", 300).returncode != 0:
			return ["no 'telephony: pin required' (the dialog's trigger)"]
		emu("wait", inst, "--seconds", 3)  # the dialog is up and drawn
		for keys, want in [(["0"] * 4 + ["f1"], "telephony: pin wrong"),
		                   (["1", "2", "3", "4", "f1"], "telephony: pin ok")]:
			emu("key", inst, *keys)
			r = emu("wait", inst, "--serial", want, "--timeout", 60)
			if r.returncode != 0:
				failures.append(f"no '{want}' after the keys {' '.join(keys)}")
				break
		serial = ROOT / "build/run" / inst / "serial.log"
		tx = transmits(serial.read_bytes()) is not False
		want = "telephony: registered" if tx else CAMPED.pattern.decode()
		if not failures and emu("wait", inst, "--serial", want, "--timeout", 120).returncode != 0:
			failures.append(f"no '{want}' after the PIN")
	finally:
		emu("stop", inst)
	serial = ROOT / "build/run" / inst / "serial.log"
	if serial.exists():
		log = strip(serial.read_text(errors="replace"))
		if re.search(r"assert|panic|stack overflow|Data abort|Prefetch abort", log):
			failures.append("a crash line in the PIN pass's log")
		if transmits(log.encode()) is False:
			failures += [f"after the PIN: {f}" for f in receive_only(log)]
		for line in log.splitlines():
			if "telephony: pin" in line or re.match(r"telephony: (registered|unregistered \S+ signal [1-9]|transmit )", line):
				print(f"{board}: {line.strip()[-110:]}")
	return failures


# check.sh runs the boards at once.
HTTP_PORTS = {"el71": 18099, "s75": 18098, "s68": 18097, "e71": 18096, "c81": 18095}
# Agave's own start page answers with status 0.
LOADED = re.compile(rb"agave: (response|failed) (?!0 )[^\r\n]*\r?\n")


def both_pass(board, name, args):
	"""One boot: GSM service and GPRS data together (D64)."""
	sys.path.insert(0, str(ROOT / "test/emu"))
	from uidemo import Phone, boot_screen_gone, emu_ok

	inst = name
	failures = []
	port = HTTP_PORTS[board]
	if not args.no_build:
		run = subprocess.run([sys.executable, str(ROOT / "tools/fw89.py"), "build", "--board", board,
		                      "--debug"], cwd=ROOT, stdout=subprocess.PIPE,
		                     stderr=subprocess.STDOUT, text=True, errors="replace")
		if run.returncode != 0:
			return [f"the build failed: {run.stdout.strip().splitlines()[-1:] }"]
	flash = ROOT / "tmp" / f"{inst}-flash" / "flash.bin"
	flash.parent.mkdir(parents=True, exist_ok=True)
	if subprocess.run([sys.executable, str(ROOT / "tools/fw89.py"), "flash", "--board", board,
	                   "--debug", "--no-samples", "--out", str(flash)],
	                  cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT).returncode != 0:
		return ["flash failed"]
	www = ROOT / "build/run" / inst / "www"
	server = None
	uplink = Uplink(inst)
	# About shows the IMEI: the emulator's default test identity, never a fullflash sidecar's.
	emu("start", inst, "--device", f"siemens-{board}", "--flash", str(flash), "--serial",
	    "--gsm-gsmtap", uplink.host, "--siemens-imei", "490154203237518", "--siemens-esn", "12345678")
	try:
		# The page by address: a server of the test on the host (the emulator's network reaches it
		# as 10.0.2.2). It starts after emu.py start, which clears the instance's directory.
		www.mkdir(parents=True, exist_ok=True)
		(www / "index.html").write_text("<html><body><p>FW89, GSM and GPRS in one image</p></body></html>\n")
		server = subprocess.Popen([sys.executable, "-m", "http.server", str(port), "--bind", "0.0.0.0",
		                           "--directory", str(www)], stdout=subprocess.DEVNULL,
		                          stderr=subprocess.DEVNULL)
		phone = Phone(inst, board)
		if not emu_ok("wait", inst, "--serial", r"fw89_main: bus OK", "--timeout", 90):
			return ["no \"fw89_main: bus OK\""]
		if b"input: END held at start" in phone.log.read_bytes() and not phone.wait(
				re.compile(rb"input: END released\r?\n"), 0, timeout=60):
			return ["no \"input: END released\""]
		started = phone.wait(re.compile(rb"telephony: (start both -?[0-9]+|the app (?:returned|exited)[^\r\n]*)\r?\n"),
		                     0, timeout=180)
		if not started or not started.group(1).startswith(b"start both"):
			why = strip(started.group(0).decode()).strip() if started else "nothing after the banner"
			return [f"the app did not start ({why})"]

		# Keep the screen awake and keypad unlocked for the entire pass.
		if not emu_ok("serial", inst, "--send", r"fw89 test-cfg hold=1\r", "--expect", r"test-cfg: OK",
		              "--timeout", 20):
			return ["no \"test-cfg: OK\""]
		# The keys (the call's Done, END, *#06#) must not land on the boot screen or on "Battery
		# low", which hold=1 would keep over every screen.
		if not boot_screen_gone(inst):
			return ["the boot screen or \"Battery low\" stays up"]

		def await_(pattern, what, timeout, start=0):
			m = phone.wait(re.compile(pattern.encode()), start, timeout=timeout)
			if not m:
				failures.append(what)
			return m

		def online():
			"""The location update, GPRS, the call: False when a step that the rest needs failed."""
			# Each step needs the ones before it: a missing one ends the pass (or, for GPRS, skips the
			# pages) instead of waiting out every later step's timeout.
			# The line ends with layer23's colour code, not right after "SIM".
			if not await_(r"Updating LOCI on SIM", "no location update (Updating LOCI missing)", 600) or \
					not await_(r"telephony: registered [^\r\n]* number \+\d+\r?\n",
					           "no registration with the SIM's number on the console", 60):
				return False
			gprs = bool(await_(r"Attach success[^\r\n]*\r?\n", "no GPRS attach (Attach success)", 300) and
			            await_(r"Rx SM Activate PDP Context Accept[^\r\n]*\r?\n",
			                   "no PDP context (Activate PDP Context Accept)", 240))
			start = phone.size()
			if gprs:
				if not emu_ok("serial", inst, "--send", r"fw89 net status\r", "--expect", r"net: OK",
				              "--timeout", 20):
					failures.append("no \"fw89 net status\" answer")
					return False
				if not phone.wait(re.compile(rb"net: if fw89tun0 (?!0\.0\.0\.0)(\S+) RUNNING"), start,
				                  timeout=10):
					failures.append("the TUN has no address")
					gprs = False

			def fetch(tag, start):
				if not gprs:
					return None
				emu_ok("serial", inst, "--send", r"fw89 app-open agave http://10.0.2.2:%d/\r" % port,
				       "--expect", r"app-open: OK", "--timeout", 20)
				m = phone.wait(LOADED, start, timeout=240)
				if not m:
					failures.append(f"{tag}: no answer to the page by address over GPRS")
				elif m.group(1) == b"failed":
					failures.append(f"{tag}: {strip(m.group(0).decode()).strip()}")
				return m

			m = fetch("GPRS before the call", phone.size())
			if m:
				print(f"{board}: {strip(m.group(0).decode()).strip()[:110]}")
			# The call, as an app dials it (the same request as the dialler's Call key).
			start = phone.size()
			if not emu_ok("serial", inst, "--send", r"fw89 call dial 1000\r",
			              "--expect", r"telephony: call outgoing dialing 1000", "--timeout", 60):
				failures.append("no 'telephony: call outgoing dialing 1000' after fw89 call dial")
				return False
			await_(r"Received 'RR_EST_CNF' from RR in state wait for RR connection \(MM connection\)[^\r\n]*\r?\n",
			       "the call got no dedicated channel (no RR_EST_CNF for the MM connection)", 180, start)
			await_(r"CM SERVICE REQUEST[^\r\n]*\r?\n", "no CM SERVICE REQUEST on the dedicated channel", 60, start)
			m = await_(r"telephony: call ended[^\r\n]*\r?\n", "no 'telephony: call ended'", 180, start)
			if m:
				print(f"{board}: {strip(m.group(0).decode()).strip()[:110]}")
			# Back on the cell first: right after the release the layer re-syncs, and a page asked for
			# meanwhile waits out its uplink's timers (T3180). The status line does not come again
			# when the registration never changed; MM's return to idle does.
			if not await_(r"-> MM IDLE, normal service", "not back in service after the call", 120,
			              m.end() if m else start):
				return False
			# Done on the call's last screen, which hold=1 keeps (it is in front of every app).
			emu("key", inst, "f2")
			emu("wait", inst, "--seconds", 1)
			m = fetch("GPRS after the call", phone.size())
			if m:
				print(f"{board}: {strip(m.group(0).decode()).strip()[:110]}")
			return True

		if transmits(phone.log.read_bytes()) is not False:
			if not online():
				return failures
			# Without a dedicated switcher key, END opens the switcher first (D213).
			if err := phone.command("test-cfg trace=1 hold=1"):
				return failures + [err]
			paths = ("home",) if "app_switcher" in phone.keys else ("switcher", "home")
			for path in paths:
				start = phone.size()
				if not emu_ok("key", inst, phone.keys["end"]):
					return failures + [f"END failed on the way to {path}"]
				if err := phone.await_path(path, start):
					return failures + [err]
		# Receive only (D38): camp and stay idle without requesting access.
		elif not await_(CAMPED.pattern.decode(), "no cell camped on (telephony: unregistered ... signal)",
		                600) or not await_(r"telephony: summary 30 ", "no 'telephony: summary 30'", 300):
			return failures
		# *#06# opens About from Home regardless of the installed apps.
		# The initial selection is Device (2/10), Phone number is 6/10.
		# About's golden: the fixed clock, date, build date and commit and the status bar's battery,
		# as the other About tests have them.
		if err := phone.command("test-cfg trace=1 hold=1 clock=14:41 date=2026-12-06 build=fixed"):
			return failures + [err]
		if err := phone.command("ui-status batt=76 charging=0"):
			return failures + [err]
		start = phone.size()
		for key in ("star", "hash", "0", "6", "hash"):
			if not emu_ok("key", inst, phone.keys[key]):
				return failures + [f"About shortcut failed at {key}"]
			emu("wait", inst, "--seconds", 1)
		if err := phone.await_path("about/about", start):
			return failures + [err]
		for _ in range(4):
			if not emu_ok("key", inst, phone.keys["down"]):
				return failures + ["About: Down failed"]
			emu("wait", inst, "--seconds", 1)
		emu("wait", inst, "--seconds", 1)
		golden = ROOT / "test/emu" / board / "goldens" / "telephony-about.png"
		shots = ROOT / "build/run" / inst
		if args.update_goldens:
			emu("shot", inst, golden)
		elif emu("shot", inst, shots / "both-about.png", "--compare", golden,
		         "--mask", golden.with_suffix(".mask.png")).returncode != 0:
			failures.append(f"About (the SIM's number) differs from {golden.relative_to(ROOT)}")
		emu("key", inst, "f2")
		emu("key", inst, "f4")
		emu_ok("serial", inst, "--send", r"fw89 telephony report\r",
		       "--expect", r"telephony: l1ctl tx=", "--timeout", 20)
	finally:
		if server:
			server.terminate()
		emu("stop", inst)
		uplink.stop()
	serial = ROOT / "build/run" / inst / "serial.log"
	log = strip(serial.read_text(errors="replace")) if serial.exists() else ""
	tx = transmits(log.encode()) is not False
	if tx:
		failures += check_classmarks(board, uplink.l3)
	else:
		print(f"{board}: receive only: {uplink.uplink} uplink and {uplink.downlink} downlink bursts on the air")
		failures += receive_only(log)
		if uplink.uplink:
			failures.append(f"receive only, yet {uplink.uplink} uplink bursts on the air")
		if not uplink.downlink:
			failures.append("no downlink burst on the air (the GSMTAP copy)")
	if "telephony: l1 start 0" not in log:
		failures.append("the layer did not start")
	if "Requesting channel failed" in log:
		failures.append("the RR gave up on a RACH (Requesting channel failed)")
	# Before the call: no TBF may have timed out. During one the dedicated channel takes the
	# receiver, and a transfer then running ends by its timers (FW89's doc/gsm.md, "Open").
	if re.search(r"Timeout of T31(68|80|82|90)|T3168 timeout", log.split("telephony: call outgoing dialing")[0]):
		failures.append("a TBF timeout before the call (an establishment or a final acknowledgement "
		                "that never came)")
	if re.search(r"assert|panic|stack overflow|Data abort|Prefetch abort", log):
		failures.append("a crash line in the log")
	reports = re.findall(r"^telephony: l1 requests (.*) \| indications (.*)$", log, re.M)
	if not reports:
		failures.append("no answer to fw89 telephony report")
	else:
		inds = dict(p.split("=") for p in reports[-1][1].split())
		reqs = dict(p.split("=") for p in reports[-1][0].split())
		if not tx:
			if int(inds.get("data_ind", 0)) < 1:
				failures.append("no block of the cell reached the stack (data_ind=0)")
		elif int(reqs.get("dm_est", 0)) < 2 or int(inds.get("data_ind", 0)) < 100:
			# The location update's channel and the call's, and the cell's blocks after them: in
			# idle mode only the own paging block once per paging period and the BCCH when due
			# (DRX, FW89 D86), so about two a second.
			failures.append(f"layer 1 traffic after the calls too low (dm_est={reqs.get('dm_est')}, "
			                f"data_ind={inds.get('data_ind')})")
	for line in log.splitlines():
		if "Attach success" in line or "PDP Context Accept" in line:
			print(f"{board}: {line.strip()[-110:]}")
	return failures


def main():
	parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	parser.add_argument("--board", action="append", choices=tuple(HTTP_PORTS))
	parser.add_argument("--name", default="telephony", help="instance name prefix")
	parser.add_argument("--seconds", type=float, default=120, help="emulator seconds per board")
	parser.add_argument("--no-build", action="store_true")
	parser.add_argument("--both", action="store_true",
	                    help="only the last pass (GSM service and GPRS in one boot)")
	parser.add_argument("--update-goldens", action="store_true",
	                    help="write the About goldens (telephony-about.png) instead of comparing")
	args = parser.parse_args()

	if not (ROOT / "build/osmocom-src/osmocom-bb").is_dir():
		print("skipped (no Osmocom sources: run tools/telephony/fetch_osmocom.py first)")
		return SKIP
	ran, ok = 0, True
	for board in args.board or ["el71", "s75"]:
		if not os.environ.get(f"FW89_FULLFLASH_{board.upper()}"):
			print(f"{board}: skipped (FW89_FULLFLASH_{board.upper()} not set)")
			continue
		ran += 1
		name = f"{args.name}-{board}"
		if not args.both:
			ok = registration_pass(board, name, args) and ok
		both = both_pass(board, f"{name}-both", args)
		for failure in both:
			print(f"FAIL {board}: both: {failure}")
		serial = ROOT / "build/run" / f"{name}-both" / "serial.log"
		if both:
			ok = False
		elif serial.exists() and transmits(serial.read_bytes()) is False:
			print(f"PASS {board}: receive only in one boot: transmit refused once, camped, "
			      "no uplink burst, no registration, About")
		else:
			print(f"PASS {board}: GSM service and GPRS in one boot: location update, number, "
			      "page over GPRS, call dialled, page again, About")
	if not ran:
		return SKIP
	return 0 if ok else 1


def registration_pass(board, name, args):
	"""The registration, then the PIN on the same flash; True when both passed."""
	cmd = [sys.executable, str(ROOT / "tools/fw89.py"), "run", "--board", board, "--debug",
	       "--seconds", str(args.seconds), "--name", name, "--no-samples", "--keep",
	       *(["--no-build"] if args.no_build else [])]
	serial = ROOT / "build/run" / name / "serial.log"
	serial.unlink(missing_ok=True)  # judged on this run's log only, never on an older run's
	r = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
	                   text=True, errors="replace")
	emu("serial", name, "--send", r"fw89 telephony report\r", "--expect", r"telephony: l1ctl tx=",
	    "--timeout", 20)
	emu("stop", name)
	log = strip(r.stdout)
	own = strip(serial.read_text(errors="replace")) if serial.exists() else ""
	if own:
		log = own + "\n" + log
	failures, summary = check(log, own)
	if r.returncode != 0:
		failures.append(f"fw89.py run exited {r.returncode}: the build or the run failed")
	if failures:
		# The build's and the run's last words, for the log.
		for line in strip(r.stdout).splitlines()[-15:]:
			print(f"{board}: {line[:160]}")
	for line in own.splitlines():
		if "Updating LOCI" in line or "received IMSI" in line or \
				"LOCATION UPDATING ACCEPT" in line or line.startswith("telephony: l1 start") or \
				line.startswith("telephony: transmit "):
			print(f"{board}: {re.sub(r'^\S+:\d+ ', '', re.sub(r'^.*<[0-9a-f]+> ', '', line))[-110:]}")
	for failure in failures:
		print(f"FAIL {board}: {failure}")
	print(f"{'PASS' if not failures else 'FAIL'} {board}: telephony: {summary}")
	flash = ROOT / "build/run" / name / "flash.bin"
	pin = pin_pass(board, name, flash) if flash.exists() else ["no flash.bin to boot again"]
	for failure in pin:
		print(f"FAIL {board}: PIN: {failure}")
	if not pin:
		print(f"PASS {board}: telephony: PIN dialog unlocked the SIM")
	return not failures and not pin


if __name__ == "__main__":
	sys.exit(main())
