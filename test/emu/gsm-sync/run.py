#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""S8.2 GSM sync test: FW89's own layer-1 code scans the bands, finds the FCCH and decodes the SCH
of the emulator's built-in cell, on each board whose fullflash is named.

  test/emu/gsm-sync/run.py [--board el71|s75 ...] [--name PREFIX] [--timeout S] [--no-build]

gsm_sync.c is a HAL-test suite (test/hal/tap.h) built on os/bare with the stock-stream reader of
platform/dsp; tools/emu/haltest.py builds, runs and judges it. Needs FW89_FULLFLASH_<BOARD>; exits
77 ("skip") when no board's fullflash is set. Prints the BSIC and frame number lines.
"""
import argparse
import os
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tools'))
from siegsm_paths import ROOT  # noqa: E402
sys.path.insert(0, str(ROOT / "tools/emu"))

import haltest  # noqa: E402

SKIP = 77
FILES = [HERE / "gsm_sync.c", HERE / "mem.c", ROOT / "platform/dsp/stream.c", ROOT / "platform/dsp/sha256.c",
         ROOT / "platform/gsm/rf_detect.c"]


def main():
	parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	parser.add_argument("--board", action="append", choices=["el71", "e71", "s75", "s68"])
	parser.add_argument("--name", default="gsm-sync", help="instance name prefix")
	parser.add_argument("--timeout", type=float, default=600, help="seconds per board")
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
			if line.startswith(("# BSIC", "# FCCH", "# SCH", "# strongest 1", "# frame interrupt")):
				print(f"{board}: {line[2:]}")
		for failure in failures:
			print(f"FAIL {board}: {failure}")
		print(f"{'PASS' if not failures else 'FAIL'} {board}: gsm-sync: {summary}")
		ok = ok and not failures
	if not ran:
		return SKIP
	return 0 if ok else 1


if __name__ == "__main__":
	sys.exit(main())
