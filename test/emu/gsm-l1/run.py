#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""GSM layer 1 test: platform/gsm-l1 scans, finds and camps on the emulator's built-in cell, reads
its BCCH and CCCH, sends an access burst, gets its Immediate Assignment and talks LAPDm on the
SDCCH, on each board whose fullflash is named.

  test/emu/gsm-l1/run.py [--board el71|s75 ...] [--name PREFIX] [--timeout S] [--no-build]

gsm_l1_test.c is a HAL-test suite (test/hal/tap.h) built on os/bare with the DSP manager and
platform/gsm-l1; tools/emu/haltest.py builds, runs and judges it. Needs FW89_FULLFLASH_<BOARD>;
exits 77 ("skip") when no board's fullflash is set. Prints the FBSB, RACH and SDCCH lines.
"""
import argparse
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tools'))
from siegsm_paths import ROOT, SIEGSM  # noqa: E402
sys.path.insert(0, str(ROOT / "tools/emu"))

import haltest  # noqa: E402

SKIP = 77
PLATFORM = ROOT / "platform"
FILES = [HERE / "gsm_l1_test.c", HERE / "pcm_stub.c", HERE.parent / "gsm-sync" / "mem.c",
         PLATFORM / "dsp" / "manager.c", PLATFORM / "dsp" / "stream.c",
         PLATFORM / "dsp" / "hang.c",
         PLATFORM / "dsp" / "sha256.c", PLATFORM / "dsp" / "personality.c",
         PLATFORM / "dsp" / "flac.c", PLATFORM / "dsp" / "synth.c", PLATFORM / "dsp" / "fir.c",
         PLATFORM / "pmic" / "route.c",
         PLATFORM / "gsm" / "siegsm_l1hw.c", PLATFORM / "gsm" / "siegsm_l1hw_sgold2.c",
         PLATFORM / "gsm" / "rf_detect.c", PLATFORM / "gsm" / "eelite_copy.c",
         *(SIEGSM / "platform/gsm-l1").glob("*.c"), *(SIEGSM / "platform/gsm-l1/sgold2").glob("*.c")]


def main():
	parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	parser.add_argument("--board", action="append", choices=["el71", "e71", "s75", "s68"])
	parser.add_argument("--name", default="gsm-l1", help="instance name prefix")
	parser.add_argument("--timeout", type=float, default=900, help="seconds per board")
	parser.add_argument("--no-build", action="store_true")
	args = parser.parse_args()

	ran, ok = 0, True
	for board in args.board or ["el71", "s75"]:
		base = os.environ.get(f"FW89_FULLFLASH_{board.upper()}")
		if not base:
			print(f"{board}: skipped (FW89_FULLFLASH_{board.upper()} not set)")
			continue
		ran += 1
		log, trace = haltest.emulate(board, FILES, str(Path(base).resolve()),
			f"{args.name}-{board}", args.timeout, not args.no_build)
		log = log.replace("\0", "")
		print(log, end="" if log.endswith("\n") else "\n")
		failures, summary = haltest.check(board, log, trace, None)
		for line in log.splitlines():
			if line.startswith(("# DCS1800", "# all bands", "# FBSB", "# BCCH", "# RACH", "# SDCCH")):
				print(f"{board}: {line[2:]}")
		for failure in failures:
			print(f"FAIL {board}: {failure}")
		print(f"{'PASS' if not failures else 'FAIL'} {board}: gsm-l1: {summary}")
		ok = ok and not failures
	if not ran:
		return SKIP
	return 0 if ok else 1


if __name__ == "__main__":
	sys.exit(main())
