#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Two stock phones on the running Osmocom network (gsmnet.py start): registration, SMS, a voice
call and GPRS attach, driven over the data-cable AT interface.

  stock_check.py --out DIR [--prefix NAME] [--a DEVICE:FLASH] [--b DEVICE:FLASH]
                 [--skip sms,call,gprs] [--call-seconds S]

Phone A (IMSI 001010000001000, number 1000) texts and calls phone B (001010000001001, number
1001). Both record audio (--wav). Prints one line per check and exits 1 if any failed. Without a
TUN (gsmnet.tun_error: /dev/net/tun and CAP_NET_ADMIN) gsmnet runs no GGSN, so the PDP context
check is skipped. Logs, screenshots, WAVs and
the BSC's channel table during the call go to DIR; the instances are stopped at the end.
"""
import argparse
import os
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from siegsm_paths import ROOT  # noqa: E402

sys.path.insert(0, str(ROOT / 'tools/emu'))
import gsmnet  # noqa: E402

if (ROOT / 'tools/emu/emu.py').is_file():
    import emu  # noqa: E402
else:
    emu = None

IMSI = {'a': '001010000001000', 'b': '001010000001001'}
NUMBER = {'a': '1000', 'b': '1001'}
SMS_TEXT = 'FW89 S8.1'


def gsm7_pack(text):
    bits, nbits, out = 0, 0, bytearray()
    for ch in text.encode('ascii'):
        bits |= ch << nbits
        nbits += 7
        while nbits >= 8:
            out.append(bits & 0xff)
            bits >>= 8
            nbits -= 8
    if nbits:
        out.append(bits & 0xff)
    return bytes(out)


def submit_pdu(number, text):
    """SMS-SUBMIT TPDU (without SMSC address) to a short national number, GSM 7-bit."""
    digits = number + ('F' if len(number) % 2 else '')
    swapped = ''.join(digits[i + 1] + digits[i] for i in range(0, len(digits), 2))
    tpdu = bytes([0x11, 0x00, len(number), 0x81]) + bytes.fromhex(swapped) + \
        bytes([0x00, 0x00, 0xAA, len(text)]) + gsm7_pack(text)
    return tpdu


class Phone:
    def __init__(self, name, device, flash):
        self.name, self.device, self.flash = name, device, flash

    def at(self, command, expect=r'(OK|ERROR[^\r]*|\+CM[SE] ERROR[^\r]*)\r\n', timeout=30):
        log = emu.rundir(self.name) / 'serial.log'
        offset = log.stat().st_size
        emu.serial_send(self.name, (command + '\r').encode())
        end = emu.serial_expect(self.name, expect, timeout, offset)
        return log.read_bytes()[offset:end].decode(errors='replace').replace('\r', '')

    def wait(self, regex, timeout):
        return emu.serial_expect(self.name, regex, timeout)


def check(results, name, ok, detail):
    results.append((name, ok))
    print(f'{"PASS" if ok else "FAIL"}  {name}: {detail}', flush=True)


def delivered_sms():
    """The MSC's count of delivered mobile-terminated SMS. The S75 stores incoming SMS in phone
    memory, which AT+CPMS/AT+CMGL don't list, so the phone can't be asked."""
    m = re.search(r'SMS MT\s*:\s*(\d+) delivered', gsmnet.vty('msc', 'show statistics'))
    return int(m.group(1)) if m else 0


def registered(phone, timeout):
    deadline = time.monotonic() + timeout
    out = ''
    while time.monotonic() < deadline:
        out = phone.at('AT+CREG?')
        if re.search(r'\+CREG: \d,[15]', out):
            return True, out.strip().splitlines()[1]
        time.sleep(5)
    return False, out.strip()


def run(a):
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    phones = {}
    for key, spec in (('a', a.a), ('b', a.b)):
        device, _, flash = spec.partition(':')
        phones[key] = Phone(f'{a.prefix}-{key}', device, os.path.expandvars(flash))
    results = []
    try:
        # Before the first location update: with authentication required, a subscriber without
        # a Ki is rejected as "IMSI unknown in HLR" and the phone stops trying.
        for key in phones:
            gsmnet.provision(IMSI[key])
        for key, p in phones.items():
            trace = a.trace_rf and key == 'a'
            emu.start(p.name, p.device, p.flash, serial=True, wav=True,
                      trace_io='TPU,RF' if trace else None, trace_time=trace,
                      gsm=emu.gsm_args(f'trxmux:{a.trxmux}'), sim=emu.sim_args(imsi=IMSI[key]))
        time.sleep(25)
        for p in phones.values():
            p.at('ATE1')
            p.at('AT+CMEE=2')
        for key, p in phones.items():
            ok, line = registered(p, 120)
            check(results, f'{key} registered', ok, line)
            cops = p.at('AT+COPS?')
            m = re.search(r'\+COPS: \d,\d,"[^"\n]*"', cops)
            check(results, f'{key} operator', m is not None, m.group(0) if m else cops.strip())
            emu.shot(p.name, out / f'{key}-idle.png')
        if not all(ok for _, ok in results):
            return results
        a_, b_ = phones['a'], phones['b']
        if 'sms' not in a.skip:
            before = delivered_sms()
            pdu = submit_pdu(NUMBER['b'], SMS_TEXT)
            r = a_.at(f'AT+CMGS={len(pdu)}', expect=r'> ', timeout=20)
            log = emu.rundir(a_.name) / 'serial.log'
            offset = log.stat().st_size
            emu.serial_send(a_.name, ('00' + pdu.hex().upper()).encode() + b'\x1a')
            try:
                end = emu.serial_expect(a_.name, r'(\+CMGS: \d+|\+CMS ERROR[^\r]*)', 90, offset)
                r = log.read_bytes()[offset:end].decode(errors='replace')
            except emu.EmuError as e:
                r = str(e)
            check(results, 'a sends SMS to b', '+CMGS:' in r, r.strip().splitlines()[-1])
            deadline, count = time.monotonic() + 120, before
            while count <= before and time.monotonic() < deadline:
                time.sleep(5)
                count = delivered_sms()
            check(results, 'b receives SMS', count > before,
                  f'MSC "SMS MT delivered" {before} -> {count}')
            emu.shot(b_.name, out / 'b-sms.png')
        if 'call' not in a.skip:
            r = a_.at(f'ATD{NUMBER["b"]};', timeout=30)
            check(results, 'a dials b', 'OK' in r, r.strip().splitlines()[-1])
            try:
                b_.wait(r'RING', 90)
                check(results, 'b rings', True, 'RING')
                r = b_.at('ATA', timeout=60)
                check(results, 'b answers', 'OK' in r, r.strip().splitlines()[-1])
                time.sleep(a.call_seconds)
                emu.shot(a_.name, out / 'a-call.png')
                emu.shot(b_.name, out / 'b-call.png')
                lchans = gsmnet.vty('bsc', 'show lchan')
                (out / 'bsc-lchans.txt').write_text(lchans)
                modes = sorted(set(re.findall(r'Channel Mode / Codec: (SPEECH\w*)', lchans)))
                check(results, 'speech channel', bool(modes), ', '.join(modes) or 'no speech lchan')
                clcc = a_.at('AT+CLCC')
                check(results, 'call active', ',0,0,0,' in clcc,
                      ' '.join(l for l in clcc.splitlines() if l.startswith('+CLCC')))
            except emu.EmuError as e:
                check(results, 'b rings', False, str(e))
            a_.at('ATH', timeout=30)
        if 'gprs' not in a.skip:
            a_.at('AT+CGDCONT=1,"IP","internet"')
            try:
                r = a_.at('AT+CGACT=1,1', timeout=150)
            except emu.EmuError:
                r = 'no answer to AT+CGACT within 150 s'
            st = a_.at('AT+CGATT?;+CGREG?', timeout=60)
            check(results, 'a GPRS attach', '+CGATT: 1' in st,
                  ' '.join(st.split()))
            if not (no_tun := gsmnet.tun_error()):
                check(results, 'a PDP context', 'OK' in r, r.strip().splitlines()[-1])
            else:
                print(f'SKIP  a PDP context: no GGSN without a TUN ({no_tun}) '
                      f'({r.strip().splitlines()[-1]})', flush=True)
    finally:
        for p in phones.values():
            emu.stop(p.name, quiet=True)
            d = emu.rundir(p.name)
            for f in ('serial.log', 'audio.wav'):
                if (d / f).exists():
                    (out / f'{p.name[-1]}-{f}').write_bytes((d / f).read_bytes())
    return results


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--out', required=True)
    ap.add_argument('--trace-rf', action='store_true', help='record phone A TPU and RF writes')
    ap.add_argument('--prefix', default='gsmcheck')
    ap.add_argument('--a', default='siemens-el71:$FW89_FULLFLASH_EL71')
    ap.add_argument('--b', default='siemens-s75:$FW89_FULLFLASH_S75')
    ap.add_argument('--trxmux', default='127.0.0.1:5750')
    ap.add_argument('--skip', default='', type=lambda s: set(filter(None, s.split(','))))
    ap.add_argument('--call-seconds', type=float, default=10)
    a = ap.parse_args()
    if emu is None:
        ap.error('set FW89_ROOT to a configured firmware checkout')
    try:
        results = run(a)
    except (emu.EmuError, OSError) as e:
        print(f'stock_check: {e}', file=sys.stderr)
        return 1
    return 0 if results and all(ok for _, ok in results) else 1


if __name__ == '__main__':
    sys.exit(main())
