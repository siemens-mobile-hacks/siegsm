#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise FR assignment, a local MNCC answer and release with one handset.

Run alone with gsmnet stopped. The handset dials 1001 and hangs up after
CONNECT ACK. Require the FACCH SABM and UA, MSC assignment completion,
a clean DSP release and continued registration after TCH teardown.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time
import gsmnet_mncc
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from siegsm_paths import ROOT, SIEGSM  # noqa: E402
SKIP = 77
ANSI = re.compile(r"\x1b\[[0-9;]*m")
IMSI = "001010000001000"


def strip(text):
	return ANSI.sub("", text.replace("\0", ""))


def emu(*args):
	return subprocess.run([sys.executable, str(ROOT / "tools/emu/emu.py"), *map(str, args)], cwd=ROOT,
	                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
	                      errors="replace")


def net(*args):
	return subprocess.run([sys.executable, str(SIEGSM / "tools/gsmnet/gsmnet.py"), *args], cwd=ROOT,
	                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
	                      errors="replace")


def read(path, offset=0):
	return strip(path.read_bytes()[offset:].decode(errors="replace")) if path.exists() else ""


def count(pattern, text):
	return len(re.findall(pattern, text, re.M))


def wait_call(serial, offset, endpoint, timeout=90):
	"""Read only this call, even when registration was printed before dialling."""
	deadline = time.monotonic() + timeout
	while time.monotonic() < deadline:
		text = read(serial, offset)
		if endpoint.failure or endpoint.released.is_set() or re.search(
		        r"telephony: (?:call ended|tch end)|PANIC|up_assert", text):
			return False
		if endpoint.connected.is_set() and "telephony: call outgoing active 1001" in text:
			return True
		time.sleep(0.1)
	return False


def assignment_complete(msc):
	# "Assignment done in unexpected CC state" is an error in OsmoMSC 1.16.
	return ("Assignment Complete: RAN:" in msc and
	        "Assignment done in unexpected CC state" not in msc)


def returned_to_idle(text, start):
	"""Only changes are reported. Registration can predate this call, the release cannot."""
	call = text[start:]
	end = re.search(r"^telephony: tch end .*", call, re.M)
	states = re.findall(r"^telephony: (?:registered|roaming|unregistered|searching|off|gsm off|pin required) .*? signal \d",
	                    text, re.M)
	return bool(end and "-> MM IDLE, normal service" in call[end.end():] and states and
	            re.match(r"telephony: registered .* signal [1-9]", states[-1]))


def run(board, inst, no_build):
	# inst: the instance's name; its flash is outside the instance's directory, which
	# emu.py start clears
	flash = ROOT / "build/run" / f"{inst}-flash" / "flash.bin"
	flash.parent.mkdir(parents=True, exist_ok=True)
	fw89 = [sys.executable, str(ROOT / "tools/fw89.py")]
	if not no_build and subprocess.run(fw89 + ["build", "--board", board, "--debug"], cwd=ROOT).returncode:
		return ["the build failed"]
	if subprocess.run(fw89 + ["flash", "--board", board, "--debug", "--no-samples", "--out", str(flash)],
	                  cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT).returncode:
		return ["flash failed"]
	failures = []
	if net("status").returncode == 0:
		return ["run alone with gsmnet stopped (requires the test's MNCC socket)"]
	# Nonzero NCC and BCC expose a swapped BSIC and sync selector in RACH.
	r = net("start", "--cells", "1", "--bsic", "47", "--codecs", "fr", "--mncc")
	print(f"gsmnet: {r.stdout.strip().splitlines()[-1] if r.stdout.strip() else r.returncode}")
	if r.returncode != 0:
		return [f"the Osmocom network did not start: {r.stdout.strip()[-200:]}"]
	logs = ROOT / "build/gsmnet/logs"
	endpoint = gsmnet_mncc.AnsweringEndpoint()
	connected = started = False
	try:
		endpoint.start(logs.parent)
		connected = True
		if net("subscriber", IMSI).returncode:
			return ["could not provision the caller"]
		r = emu("start", inst, "--device", f"siemens-{board}", "--flash", str(flash), "--serial",
		        "--gsm", "trxmux", "--sim-imsi", IMSI)
		if r.returncode != 0:
			return [f"the emulator did not start: {r.stdout.strip()[-200:]}"]
		started = True
		if emu("wait", inst, "--serial", r"telephony: registered 001-01 signal [1-9]", "--timeout", 600).returncode != 0:
			return ["no 'telephony: registered' on the Osmocom network"]
		serial = ROOT / "build/run" / inst / "serial.log"
		if not re.search(r"telephony: serving arfcn 512 bsic 47\b", read(serial)):
			failures.append("missing synchronization to the BSIC 47 test cell")
		start = len(read(serial))
		offset = serial.stat().st_size
		net_offsets = {n: (logs / f"{n}.log").stat().st_size for n in ("bsc", "msc")}
		if emu("serial", inst, "--send", "fw89 call dial 1001\r", "--expect", "fw89: call dial 0",
		       "--timeout", 10).returncode:
			failures.append("dial command failed")
		elif not wait_call(serial, offset, endpoint):
			failures.append("call did not reach active with MNCC CONNECT ACK")
		elif emu("serial", inst, "--send", "fw89 call hangup\r", "--expect", "fw89: call hangup 0",
		         "--timeout", 10).returncode:
			failures.append("hangup command failed")
		else:
			deadline = time.monotonic() + 90
			while time.monotonic() < deadline:
				if endpoint.released.is_set() and returned_to_idle(read(serial), start):
					break
				time.sleep(0.2)
			else:
				failures.append("missing MNCC release or registration after TCH teardown")
		text = read(serial, offset)
		for line in text.splitlines():
			if re.search(r"telephony: (call|tch)", line):
				print(f"{board}: {line.strip()[-150:]}")
		if "telephony: tch tn " not in text:
			failures.append("no 'telephony: tch tn': the assignment did not reach layer 1")
		if not re.search(r"^telephony: tch ul facch: 01 3f 01 ", text, re.M):
			failures.append("no SABM sent on the traffic channel")
		if not re.search(r"^telephony: tch dl facch fn \d+ crc 0: 01 73 01 ", text, re.M):
			failures.append("no UA received on the traffic channel: the assignment was not acknowledged")
		end = re.search(r"^telephony: tch end (.*)$", text, re.M)
		if not end:
			failures.append("no traffic channel release")
		else:
			print(f"{board}: telephony: tch end {end.group(1)}")
			m = re.search(r"bad=(\d+)", end.group(1))
			if not m or m.group(1) != "0":
				failures.append("a block the DSP flagged on the traffic channel")
		if "telephony: call ended (cause 16)" not in text:
			failures.append("no normal call clearing")
		if re.search(r"assert|panic|stack overflow|Data abort|Prefetch abort", text):
			failures.append("a crash line in the log")
		bsc, msc = (read(logs / f"{n}.log", net_offsets[n]) for n in ("bsc", "msc"))
		if not assignment_complete(msc):
			failures.append("the MSC did not confirm a successful assignment")
		if re.search(r"[Aa]ssignment (failed|Failure)", bsc + msc):
			failures.append("the network reports an assignment failure")
		(logs.parent / f"{inst}-call.txt").write_text(text)
	finally:
		try:
			if started:
				emu("stop", inst)
			if connected:
				endpoint.close()
		finally:
			net("stop")
	return failures


def main():
	parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	parser.add_argument("--board", action="append", choices=["el71", "e71", "s68"])
	parser.add_argument("--name", default="gsmnet-call")
	parser.add_argument("--no-build", action="store_true")
	args, _ = parser.parse_known_args()
	if not (ROOT / "build/osmocom-src/osmocom-bb").is_dir():
		print("skipped (no Osmocom sources: run tools/telephony/fetch_osmocom.py first)")
		return SKIP
	if not shutil.which("osmo-bsc") or not shutil.which("osmo-bts-trx"):
		print("skipped (no Osmocom network programs: doc/gsm-test-network.md)")
		return SKIP
	ran, ok = 0, True
	for board in args.board or ["el71"]:
		if not os.environ.get(f"FW89_FULLFLASH_{board.upper()}"):
			print(f"{board}: skipped (FW89_FULLFLASH_{board.upper()} not set)")
			continue
		ran += 1
		failures = run(board, args.name, args.no_build)
		for f in failures:
			print(f"FAIL {board}: {f}")
		if not failures:
			print(f"PASS {board}: a TCH/F was assigned, established on FACCH and released on the Osmocom network")
		ok = ok and not failures
	return SKIP if not ran else 0 if ok else 1


if __name__ == "__main__":
	sys.exit(main())
