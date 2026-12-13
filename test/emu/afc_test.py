#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The AFC start value against the stock (D38, doc/hw/gsm-l1-rf.md facts 27-34): the stock firmware
of the base flash and the FW89 debug image each boot with the AFC traced, on board files that put
the temperature sensor's input (analog M_0) at 9300 Ohm (the emulator's default, about 22 C),
3 kOhm (about 63 C) and 20 kOhm (the code clips: -30.0 C). The stock's first AFCVAL with ENAFC is
its model at its start-up reading of that input (fact 33); FW89's first one, at layer 1's start,
must be the same value, and FW89's `fw89 telephony report` must say the value is the model's
("ok"). Both values are taken from the traces at run time: nothing of the phone's calibration is
kept here.

  test/emu/afc_test.py [--board el71|s75 ...] [--ohm N ...] [--name PREFIX] [--no-build]

Needs FW89_FULLFLASH_<BOARD>; exits 77 ("skip") without any. The traces are
build/run/<name>-<board>-<ohm>-{stock,fw89}/trace.log; the instances are stopped.
"""
import argparse
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from siegsm_paths import ROOT  # noqa: E402
sys.path.insert(0, str(ROOT / "tools/emu"))
import emu as emu_driver  # noqa: E402

SKIP = 77
OHMS = [9300, 3000, 20000]
AFCVAL = re.compile(r"\[\s*([0-9.]+)\] \[AFC\]\s+WRITE\[\d\] F6300010: ([0-9A-F]+)")
AFC_LINE = re.compile(r"telephony: l1 afc start=([0-9a-f]{4}) temperature=(\S+)C correction=(-?\d+) "
                      r"mode=(\d) (.*)")


def emu(*args):
	return subprocess.run([sys.executable, str(ROOT / "tools/emu/emu.py"), *map(str, args)], cwd=ROOT,
	                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")


def board_file(board, ohm, name):
	"""A board file extending the emulator's with the temperature sensor's input M_0 at ohm."""
	base = emu_driver.emulator_boards() / f"siemens-{board}.toml"
	path = ROOT / "tmp" / f"{name}-{board}-m0-{ohm}.toml"
	path.parent.mkdir(parents=True, exist_ok=True)
	path.write_text(f'[board]\nextends = "{os.path.relpath(base, path.parent)}"\n\n'
	                f'[analog]\nM_0 = {{ type = "resistor", value = {ohm} }}\n')
	return path


def first_enabled(log, end):
	"""The first AFCVAL written with ENAFC in a growing trace: (time, value) or None."""
	while not log.exists() and time.monotonic() < end:
		time.sleep(0.5)
	if not log.exists():
		return None
	with open(log, errors="replace") as f:
		rest = ""
		while time.monotonic() < end:
			chunk = f.read(1 << 20)
			if not chunk:
				time.sleep(0.5)
				continue
			lines = (rest + chunk).split("\n")
			rest = lines.pop()
			for text in lines:
				m = AFCVAL.search(text)
				if m and int(m.group(2), 16) & 0x8000:
					return float(m.group(1)), int(m.group(2), 16)
	return None


def run(inst, flash, device, timeout, fw89):
	"""Boots with the AFC traced: the first enabled AFCVAL, FW89's report line, failures."""
	run_dir = ROOT / "build/run" / inst
	for name in ("trace.log", "serial.log"):
		(run_dir / name).unlink(missing_ok=True)
	r = emu("start", inst, "--device", device, "--flash", flash, "--accessory", "data-cable",
	        "--serial", "--trace-io", "AFC", "--trace-time")
	if r.returncode != 0:
		return None, None, f"{inst}: the emulator didn't start: {r.stdout.strip()[-200:]}"
	try:
		first = first_enabled(run_dir / "trace.log", time.monotonic() + timeout)
		if not first:
			return None, None, f"{inst}: no AFCVAL with ENAFC within {timeout:.0f} s"
		if not fw89:
			return first, None, None
		r = emu("wait", inst, "--serial", r"telephony: l1 start 0", "--timeout", timeout)
		if r.returncode != 0:
			return first, None, f"{inst}: no 'telephony: l1 start 0'"
		emu("serial", inst, "--send", r"fw89 telephony report\r", "--expect",
		    r"telephony: l1 afc start=[^\n]*\n", "--timeout", 60)
	finally:
		emu("stop", inst)
	m = None
	for m in AFC_LINE.finditer((run_dir / "serial.log").read_text(errors="replace")):
		pass
	if not m:
		return first, None, f"{inst}: no afc line in the report"
	return first, m, None


def main():
	parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	parser.add_argument("--board", action="append", choices=["el71", "s75"])
	parser.add_argument("--ohm", action="append", type=int)
	parser.add_argument("--name", default="afc")
	parser.add_argument("--timeout", type=float, default=600,
	                    help="host seconds per boot: a guard only; the trace decides")
	parser.add_argument("--no-build", action="store_true")
	args = parser.parse_args()

	ran, ok = 0, True
	for board in args.board or ["el71", "s75"]:
		base = os.environ.get(f"FW89_FULLFLASH_{board.upper()}")
		if not base:
			print(f"{board}: skipped (FW89_FULLFLASH_{board.upper()} not set)")
			continue
		ran += 1
		if not args.no_build and subprocess.run(
		        [sys.executable, str(ROOT / "tools/fw89.py"), "build", "--board", board, "--debug"],
		        cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT).returncode != 0:
			print(f"FAIL {board}: the build failed")
			ok = False
			continue
		flash = ROOT / "tmp" / f"{args.name}-{board}-flash" / "flash.bin"
		flash.parent.mkdir(parents=True, exist_ok=True)
		if subprocess.run([sys.executable, str(ROOT / "tools/fw89.py"), "flash", "--board", board, "--debug",
		                   "--no-samples", "--out", str(flash)], cwd=ROOT, stdout=subprocess.DEVNULL,
		                  stderr=subprocess.STDOUT).returncode != 0:
			print(f"FAIL {board}: flash failed")
			ok = False
			continue
		for ohm in args.ohm or OHMS:
			device = str(board_file(board, ohm, args.name))
			name = f"{args.name}-{board}-{ohm}"
			stock, _, err = run(f"{name}-stock", base, device, args.timeout, False)
			fw, line, err2 = (None, None, None) if err else run(f"{name}-fw89", flash, device,
			                                                    args.timeout, True)
			failures = [e for e in (err, err2) if e]
			if not failures:
				if fw[1] != stock[1]:
					failures.append(f"FW89's first AFCVAL {fw[1]:04X} at {fw[0]:.3f} s, the stock's "
					                f"{stock[1]:04X} at {stock[0]:.3f} s")
				if line.group(5).strip() != "ok":
					failures.append(f"the start value is not the model's: {line.group(5).strip()}")
				elif int(line.group(1), 16) != fw[1]:
					failures.append(f"the report's start={line.group(1)}, the trace's {fw[1]:04X}")
			for f in failures:
				print(f"FAIL {board} M_0 {ohm} Ohm: {f}")
			if failures:
				ok = False
				continue
			print(f"PASS {board} M_0 {ohm} Ohm: AFCVAL {fw[1]:04X} as the stock's "
			      f"(stock {stock[0]:.3f} s, FW89 {fw[0]:.3f} s; {line.group(2)} C, "
			      f"correction {line.group(3)}, mode {line.group(4)})")
	if not ran:
		return SKIP
	return 0 if ok else 1


if __name__ == "__main__":
	sys.exit(main())
