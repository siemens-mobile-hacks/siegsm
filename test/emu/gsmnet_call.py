#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A call on the Osmocom network: the traffic channel of platform/gsm-l1 (l1_tch.c).

The emulator's built-in cell takes no calls (CM SERVICE REJECT), so the Osmocom network of
tools/gsmnet/gsmnet.py is started (one cell, full-rate speech) and the debug image (with its
Osmocom stack, as every image, D66) boots against it with the emulator's virtual SIM
(IMSI 001010000001000). Once registered, `fw89 call dial 1001` makes the network assign a TCH/F:
the image must take it (ASSIGNMENT COMPLETE: the SABM on the fast associated control channel and
the network's UA), carry blocks both ways on it (and, when it lasts a period, on the slow one), and
take the network's CHANNEL RELEASE back to idle and a new registration. The network ends the call
itself: its MSC does not put calls through to its own subscribers here, so the call lasts about a
second, with the channel established all the same. The serial log must show
  - "telephony: tch tn N": the assignment reached the layer;
  - "telephony: tch ul facch: 01 3f 01" (the SABM) and a "telephony: tch dl facch" line with the
    network's "01 73 01" (UA);
  - "telephony: tch end facch=<n>/<n> sacch=<n>/<n> bad=0": the channel released with no block
    the DSP flagged, then "telephony: registered" again (the SACCH's 480 ms period is longer than
    such a call often is, so its counts are reported, not required);
and the BSC's log must have no "Assignment failed" for the call while the MSC's has "Assignment
done". The network's ports are fixed, so the test runs alone. Exits 77 ("skip") without the Osmocom sources, the network's programs or the
fullflash.

  test/emu/gsmnet_call.py --board el71 --name INSTANCE [--no-build]
The flash is emu_prepare's: build/check-gsmnet-call-el71/flash.bin (an instance's directory is
cleared at its start, so it does not live there).
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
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
	# The network: ours to stop only if this run started it.
	started = net("status").returncode != 0
	if started:
		r = net("start", "--cells", "1", "--codecs", "fr")
		print(f"gsmnet: {r.stdout.strip().splitlines()[-1] if r.stdout.strip() else r.returncode}")
		if r.returncode != 0:
			return [f"the Osmocom network did not start: {r.stdout.strip()[-200:]}"]
	logs = ROOT / "build/gsmnet/logs"
	try:
		net("subscriber", IMSI)
		r = emu("start", inst, "--device", f"siemens-{board}", "--flash", str(flash), "--serial",
		        "--gsm", "trxmux", "--sim-imsi", IMSI)
		if r.returncode != 0:
			return [f"the emulator did not start: {r.stdout.strip()[-200:]}"]
		if emu("wait", inst, "--serial", r"telephony: registered", "--timeout", 600).returncode != 0:
			return ["no 'telephony: registered' on the Osmocom network"]
		serial = ROOT / "build/run" / inst / "serial.log"
		offset = serial.stat().st_size
		net_offsets = {n: (logs / f"{n}.log").stat().st_size for n in ("bsc", "msc")}
		emu("serial", inst, "--send", "fw89 call dial 1001\r", "--expect", "call dial", "--timeout", 10)
		if emu("wait", inst, "--serial", r"telephony: tch end", "--timeout", 180).returncode != 0:
			failures.append("no 'telephony: tch end' after dialling: the traffic channel was not established "
			                "or not released")
		if emu("wait", inst, "--serial", r"telephony: registered 001-01 signal [1-9]", "--timeout", 600).returncode != 0:
			failures.append("no new registration after the call")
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
		if end:
			print(f"{board}: telephony: tch end {end.group(1)}")
			m = re.search(r"bad=(\d+)", end.group(1))
			if not m or m.group(1) != "0":
				failures.append("a block the DSP flagged on the traffic channel")
		if "telephony: call ended" not in text:
			failures.append("no 'telephony: call ended'")
		if re.search(r"assert|panic|stack overflow|Data abort|Prefetch abort", text):
			failures.append("a crash line in the log")
		bsc, msc = (read(logs / f"{n}.log", net_offsets[n]) for n in ("bsc", "msc"))
		if "Assignment done" not in msc:
			failures.append("the MSC's log has no 'Assignment done'")
		if re.search(r"[Aa]ssignment (failed|Failure)", bsc + msc):
			failures.append("the network reports an assignment failure")
		(logs.parent / f"{inst}-call.txt").write_text(text)
	finally:
		emu("stop", inst)
		if started:
			net("stop")
	return failures


def main():
	parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	parser.add_argument("--board", action="append", choices=["el71"])
	parser.add_argument("--name", default="gsmnet-call")
	parser.add_argument("--no-build", action="store_true")
	args, _ = parser.parse_known_args()
	if not (ROOT / "build/osmocom-src/osmocom-bb").is_dir():
		print("skipped (no Osmocom sources: run tools/telephony/fetch_osmocom.py first)")
		return SKIP
	if not shutil.which("osmo-bsc") or not shutil.which("osmo-bts-trx"):
		print("skipped (no Osmocom network programs: doc/research/emulator-gsm.md)")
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
