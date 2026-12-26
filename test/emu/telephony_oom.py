#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The telephony stack without memory (doc/gsm.md, "When memory runs out"): the heap is used up
during the GPRS attach, and the phone must live through it, and attach once memory is back.

Boots the debug image on the built-in cell (the emulator's virtual SIM) and waits for the
location update, after which the GPRS attach starts. Then "fw89 heap leave 0" takes every byte
of the heap the stack does not hold already, and the stack runs on its reserve
(third_party/osmocom/port/osmo_mem.c). Checks, in order:
  - the heap is used up ("fw89: heap ... free=" under 1 KiB), and the stack says so once
    ("telephony: memory short");
  - the stack's attach timer runs out on the phone's clock while memory is short (GMM's
    "T3310 timeout" or the attach confirm), and the stack still answers
    ("fw89 telephony report"); the memory line reports the reserve's use;
  - after "fw89 heap release": the attach and the PDP context ("Attach success",
    "Rx SM Activate PDP Context Accept"), a page by address over GPRS from a server of the test
    on the host ("browser: loaded http://10.0.2.2:18096/"), and "telephony: memory back";
  - never an assertion, a panic, a data or prefetch abort, or "telephony: the app exited" (the
    stack's thread ended).
The instance is stopped; its serial log is build/run/<name>/serial.log.

  test/emu/telephony_oom.py [--board el71] [--name NAME] [--no-build]

Needs the Osmocom sources (tools/telephony/fetch_osmocom.py, build/osmocom-src) and
FW89_FULLFLASH_EL71; exits 77 ("skip") when either is missing.
"""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from telephony import LOADED, ROOT, SKIP, emu, strip  # noqa: E402

sys.path.insert(0, str(ROOT / "test/emu"))
from uidemo import Phone, emu_ok  # noqa: E402

PORT = 18096  # telephony.py's servers have 18097..18099; check.sh runs both at once
CRASH = re.compile(rb"Assert|assert failed|panic|stack overflow|Data abort|Prefetch abort|"
                   rb"telephony: the app (?:exited|returned)")
HEAP = re.compile(rb"fw89: heap used=(\d+) free=(\d+) largest=(\d+)")
MEMORY = re.compile(rb"telephony: memory reserve=(\d+) used=(\d+) peak=(\d+) served=(\d+) "
                    rb"refused=(\d+) episodes=(\d+) short=(\d)")


def run(board, inst, no_build):
	failures = []
	if not no_build:
		build = subprocess.run([sys.executable, str(ROOT / "tools/fw89.py"), "build", "--board",
		                        board, "--debug"], cwd=ROOT, stdout=subprocess.PIPE,
		                       stderr=subprocess.STDOUT, text=True, errors="replace")
		if build.returncode != 0:
			return [f"the build failed: {build.stdout.strip().splitlines()[-1:]}"]
	flash = ROOT / "tmp" / f"{inst}-flash" / "flash.bin"
	flash.parent.mkdir(parents=True, exist_ok=True)
	if subprocess.run([sys.executable, str(ROOT / "tools/fw89.py"), "flash", "--board", board,
	                   "--debug", "--no-samples", "--out", str(flash)], cwd=ROOT,
	                  stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT).returncode != 0:
		return ["flash failed"]
	www = ROOT / "build/run" / inst / "www"
	server = None
	emu("start", inst, "--device", f"siemens-{board}", "--flash", str(flash), "--serial")
	try:
		www.mkdir(parents=True, exist_ok=True)
		(www / "index.html").write_text("<html><body><p>FW89, memory back</p></body></html>\n")
		server = subprocess.Popen([sys.executable, "-m", "http.server", str(PORT), "--bind",
		                           "0.0.0.0", "--directory", str(www)],
		                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
		phone = Phone(inst, board)

		def await_(pattern, what, timeout, start=0):
			m = phone.wait(re.compile(pattern), start, timeout=timeout)
			if not m:
				failures.append(what)
			return m

		def crashed():
			m = CRASH.search(phone.log.read_bytes())
			if m:
				line_end = phone.log.read_bytes().find(b"\n", m.start())
				failures.append(f"crash: {strip(phone.log.read_bytes()[m.start():line_end].decode(errors='replace')).strip()}")
			return bool(m)

		def command(text, expect, timeout=60):
			start = phone.size()
			if not emu_ok("serial", inst, "--send", f"fw89 {text}\\r", "--expect", expect,
			              "--timeout", timeout):
				failures.append(f'no answer to "fw89 {text}"')
				return None
			return phone.wait(re.compile(expect.encode()), start, timeout=5)

		if not await_(rb"telephony: start both", "the telephony app did not start", 180):
			return failures
		if not await_(rb"telephony: reserve \d+ 0\r?\n", "no reserve at the start", 30):
			return failures
		if not await_(rb"Updating LOCI on SIM", "no location update (Updating LOCI missing)", 600):
			return failures

		start = phone.size()
		m = command("heap leave 0", r"fw89: heap used=\d+ free=\d+ largest=\d+", 300)
		if not m:
			return failures
		free = int(HEAP.search(m.group(0)).group(2))
		print(f"{board}: {strip(m.group(0).decode()).strip()}")
		if free >= 1024:
			failures.append(f"the heap was not used up ({free} bytes free)")
			return failures
		if not await_(rb"telephony: memory short[^\r\n]*\r?\n", 'no "telephony: memory short"', 120,
		              start):
			return failures
		# GMM's attach timer (T3310, 15 s) is the phone's clock: the attach was tried and its
		# timer ran out while the heap was empty.
		if not await_(rb"T3310|Rx GMMREG-ATTACH\.confirm", "the attach timer never ran out while "
		              "memory was short", 400, start):
			return failures
		if crashed():
			return failures
		m = command("telephony report", r"telephony: memory reserve=[^\r\n]*\r?\n")
		if not m:
			return failures
		mem = MEMORY.search(m.group(0))
		print(f"{board}: short: {strip(m.group(0).decode()).strip()}")
		# What the stack frees itself may end an episode before the release.
		if not mem or int(mem.group(4)) == 0:
			failures.append("the stack was not on its reserve while the heap was empty")

		start = phone.size()
		if not command("heap release", r"fw89: heap used=\d+ free=\d+ largest=\d+"):
			return failures
		gprs = bool(await_(rb"Attach success[^\r\n]*\r?\n", "no GPRS attach after the release", 400,
		                   start) and
		            await_(rb"Rx SM Activate PDP Context Accept[^\r\n]*\r?\n",
		                   "no PDP context after the release", 240, start))
		if gprs:
			at = phone.size()
			if command("net status", r"net: OK") and not phone.wait(
					re.compile(rb"net: if fw89tun0 (?!0\.0\.0\.0)(\S+) RUNNING"), at, timeout=10):
				failures.append("the TUN has no address after the release")
			at = phone.size()
			command(f"browser fetch http://10.0.2.2:{PORT}/", r"browser: OK", 20)
			m = phone.wait(LOADED, at, timeout=240)
			if not m:
				failures.append("no answer to the page by address over GPRS after the release")
			elif m.group(1) == b"failed":
				failures.append(f"after the release: {strip(m.group(0).decode()).strip()}")
			else:
				print(f"{board}: {strip(m.group(0).decode()).strip()[:110]}")
		m = await_(rb"telephony: memory back[^\r\n]*\r?\n", 'no "telephony: memory back"', 120)
		if m:
			print(f"{board}: {strip(m.group(0).decode()).strip()}")
		m = command("telephony report", r"telephony: memory reserve=[^\r\n]*\r?\n")
		mem = MEMORY.search(m.group(0)) if m else None
		if m and (not mem or mem.group(7) != b"0"):
			failures.append("memory is still short after the release")
		crashed()
		return failures
	finally:
		if server:
			server.terminate()
			server.wait()
		emu("stop", inst)


def main():
	parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
	parser.add_argument("--board", action="append", choices=["el71"])
	parser.add_argument("--name", default="telephony-oom", help="instance name prefix")
	parser.add_argument("--no-build", action="store_true")
	args = parser.parse_args()
	if not (ROOT / "build/osmocom-src/osmocom-bb").is_dir():
		print("skipped (no Osmocom sources: run tools/telephony/fetch_osmocom.py first)")
		return SKIP
	ok = True
	for board in args.board or ["el71"]:
		if not os.environ.get(f"FW89_FULLFLASH_{board.upper()}"):
			print(f"{board}: skipped (FW89_FULLFLASH_{board.upper()} not set)")
			return SKIP
		failures = run(board, f"{args.name}-{board}", args.no_build)
		for failure in failures:
			print(f"FAIL {board}: {failure}")
		if failures:
			ok = False
		else:
			print(f"PASS {board}: memory used up during the GPRS attach: on the reserve, no crash; "
			      "attached and a page over GPRS after the release")
	return 0 if ok else 1


if __name__ == "__main__":
	sys.exit(main())
