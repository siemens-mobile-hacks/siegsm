#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""GSMTAP capture and summary for the emulator and external Osmocom cells.

  gsmtap.py capture OUT.pcap [--port 4729] [--seconds S] [--pidfile FILE]
  gsmtap.py summary IN.pcap [--messages]
  gsmtap.py mux LOOPBACK.pcap --tn 2
  gsmtap.py llc IN.pcap
  gsmtap.py ip NETDEV.pcap

capture writes every GSMTAP datagram to a pcap (IPv4/UDP to port 4729, link type RAW) that
Wireshark decodes; it stops after S seconds or on SIGTERM/SIGINT. summary counts the frames per
GSMTAP type, channel and direction, and with --messages also per layer-3 message. llc reassembles
the phone's uplink LLC frames from CS-1 through CS-4 PDTCH blocks and decodes XID parameters. ip lists the
packets of a QEMU filter-dump of the built-in cell's netdev (`-- -object
filter-dump,id=d,netdev=gsm-net,file=F`).
"""
import argparse
import os
import signal
import socket
import struct
import sys
import time
from collections import Counter

GSMTAP_PORT = 4729
LINKTYPE_RAW = 101

TYPES = {0x01: 'UM', 0x02: 'ABIS', 0x03: 'UM_BURST', 0x04: 'SIM', 0x08: 'GB_LLC',
         0x09: 'GB_SNDCP', 0x10: 'OSMOCORE_LOG'}
CHANNELS = {0x01: 'BCCH', 0x02: 'CCCH', 0x03: 'RACH', 0x04: 'AGCH', 0x05: 'PCH', 0x06: 'SDCCH',
            0x07: 'SDCCH/4', 0x08: 'SDCCH/8', 0x09: 'FACCH/F', 0x0a: 'FACCH/H', 0x0b: 'PACCH',
            0x0c: 'CBCH52', 0x0d: 'PDTCH', 0x0e: 'PTCCH', 0x0f: 'CBCH51', 0x10: 'TCH/F',
            0x11: 'TCH/H'}
ACCH = 0x80
UPLINK = 0x4000

RR = {0x19: 'SI1', 0x1a: 'SI2', 0x02: 'SI2bis', 0x05: 'SI2ter', 0x07: 'SI2quater',
      0x1b: 'SI3', 0x1c: 'SI4', 0x1d: 'SI5', 0x1e: 'SI6', 0x18: 'SI8', 0x00: 'SI13',
      0x21: 'Paging Request 1', 0x22: 'Paging Request 2', 0x24: 'Paging Request 3',
      0x3f: 'Immediate Assignment', 0x39: 'Immediate Assignment Extended',
      0x3a: 'Immediate Assignment Reject', 0x35: 'Ciphering Mode Command',
      0x32: 'Ciphering Mode Complete', 0x0d: 'Channel Release', 0x15: 'Measurement Report',
      0x16: 'Classmark Change', 0x13: 'Classmark Enquiry', 0x29: 'Assignment Command',
      0x2f: 'Assignment Complete', 0x2b: 'Handover Command', 0x27: 'Paging Response',
      0x12: 'RR Status', 0x10: 'Channel Mode Modify', 0x17: 'Channel Mode Modify Ack',
      0x06: 'SI5bis', 0x3c: 'GPRS Suspension Request'}
MM = {0x08: 'Location Updating Request', 0x02: 'Location Updating Accept',
      0x04: 'Location Updating Reject', 0x01: 'IMSI Detach Indication',
      0x12: 'Authentication Request', 0x14: 'Authentication Response',
      0x11: 'Authentication Reject', 0x18: 'Identity Request', 0x19: 'Identity Response',
      0x1a: 'TMSI Reallocation Command', 0x1b: 'TMSI Reallocation Complete',
      0x21: 'CM Service Accept', 0x22: 'CM Service Reject', 0x24: 'CM Service Request',
      0x23: 'CM Service Abort', 0x32: 'MM Information', 0x31: 'MM Status'}
CC = {0x01: 'Alerting', 0x02: 'Call Proceeding', 0x03: 'Progress', 0x05: 'Setup',
      0x07: 'Connect', 0x0f: 'Connect Acknowledge', 0x25: 'Disconnect', 0x2d: 'Release',
      0x2a: 'Release Complete', 0x3d: 'Status', 0x35: 'Start DTMF', 0x31: 'Stop DTMF'}
SMS = {0x01: 'CP-DATA', 0x04: 'CP-ACK', 0x10: 'CP-ERROR'}
PDS = {3: ('CC', CC), 5: ('MM', MM), 6: ('RR', RR), 9: ('SMS', SMS), 0xb: ('SS', {})}


def pcap_header():
    return struct.pack('<IHHiIII', 0xa1b2c3d4, 2, 4, 0, 0, 65535, LINKTYPE_RAW)


def ip_checksum(header):
    s = sum(struct.unpack('!10H', header))
    s = (s >> 16) + (s & 0xffff)
    return ~(s + (s >> 16)) & 0xffff


def wrap(payload, src):
    udp = struct.pack('!HHHH', src[1], GSMTAP_PORT, 8 + len(payload), 0) + payload
    ip = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20 + len(udp), 0, 0, 64, 17, 0,
                     socket.inet_aton(src[0]), socket.inet_aton('127.0.0.1'))
    ip = ip[:10] + struct.pack('!H', ip_checksum(ip)) + ip[12:]
    return ip + udp


def capture(out, port, seconds, pidfile):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(('0.0.0.0', port))
    sock.settimeout(0.5)
    if pidfile:
        with open(pidfile, 'w') as f:
            f.write(f'{os.getpid()}\n')
    stop = []
    for sig in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sig, lambda *_: stop.append(1))
    deadline = time.monotonic() + seconds if seconds else None
    count = 0
    with open(out, 'wb', buffering=0) as f:
        f.write(pcap_header())
        while not stop and (deadline is None or time.monotonic() < deadline):
            try:
                data, src = sock.recvfrom(65535)
            except socket.timeout:
                continue
            frame = wrap(data, src)
            t = time.time()
            f.write(struct.pack('<IIII', int(t), int((t % 1) * 1e6), len(frame), len(frame)))
            f.write(frame)
            count += 1
    print(f'gsmtap: {count} frames in {out}')


def udp_packets(path):
    """Little-endian microsecond PCAP from capture() or tcpdump -i lo."""
    with open(path, 'rb') as f:
        header = f.read(24)
    if len(header) != 24 or header[:4] != b'\xd4\xc3\xb2\xa1':
        raise ValueError('expected little-endian PCAP with microsecond timestamps')
    link = struct.unpack_from('<I', header, 20)[0]
    if link not in (LINKTYPE_RAW, 1):
        raise ValueError(f'unsupported PCAP link type {link}')
    for t, frame in read_pcap_times(path):
        if link == 1:
            if frame[12:14] != b'\x08\x00':
                continue
            frame = frame[14:]
        if len(frame) < 28 or frame[0] >> 4 != 4 or frame[9] != 17:
            continue
        off = (frame[0] & 15) * 4
        if off < 20 or len(frame) < off + 8:
            continue
        src, dst, size = struct.unpack_from('!HHH', frame, off)
        if 8 <= size <= len(frame) - off:
            yield t, src, dst, frame[off + 8:off + size]


def gsmtap_packets(path):
    for t, _, dst, payload in udp_packets(path):
        if dst == GSMTAP_PORT and len(payload) >= 16:
            yield t, payload


HYPERFRAME = 26 * 51 * 2048
# gsm-osmotrx.c in pmb887x-emu dd0ab6e4fe stores 64 frames per timeslot.
DOWNLINK_FRAMES = 64


def mux_reuse(path, tn, port=5750):
    """Pairs of downlink FNs sharing a slot while the first is ahead of the last F.
    The mux sends D and the emulator sends F. These are socket timestamps,
    not the emulator's actual buffer writes or radio reads. Use a loopback
    capture from one network run. Discard the tail after the final F.
    """
    downlink = b'D' + bytes((0x10 | tn,))
    complete, slots, pending = {}, {}, {}
    for t, src, dst, msg in udp_packets(path):
        if dst == port and len(msg) == 5 and msg[:1] == b'F':
            fn = int.from_bytes(msg[1:], 'big')
            if fn >= HYPERFRAME:
                continue
            if src in complete:
                prev, start = complete[src]
                advance = (fn - prev) % HYPERFRAME
                if not 0 < advance < HYPERFRAME // 2:
                    continue
                for old, new in pending.pop(src, []):
                    yield src, old, new, prev, fn, (t - start) * 1000
            complete[src] = fn, t
        elif src == port and dst in complete and len(msg) == 155 and msg[:2] == downlink:
            fn = int.from_bytes(msg[2:6], 'big')
            if fn >= HYPERFRAME:
                continue
            key = dst, fn % DOWNLINK_FRAMES
            old = slots.get(key)
            slots[key] = fn
            if old is None or (fn - old) % HYPERFRAME != DOWNLINK_FRAMES:
                continue
            lead = (fn - complete[dst][0]) % HYPERFRAME
            if DOWNLINK_FRAMES < lead < HYPERFRAME // 2:
                pending.setdefault(dst, []).append((old, fn))


def read_pcap(path):
    for _, packet in gsmtap_packets(path):
        yield packet


def l3_name(l3):
    if len(l3) < 2:
        return None
    pd = l3[0] & 0x0f
    proto, names = PDS.get(pd, (f'PD{pd}', {}))
    mt = l3[1] & (0xff if pd in (6, 9) else 0x3f)
    return f'{proto} {names.get(mt, hex(mt))}'


def message(chan, acch, payload):
    """Layer-3 message name of a GSMTAP UM payload, or None."""
    if chan in (0x01, 0x02, 0x04, 0x05) and not acch:
        # CCCH/BCCH blocks: L2 pseudo length, then RR (rest octets follow).
        return l3_name(payload[1:]) if len(payload) > 2 and payload[1] & 0x0f == 6 else None
    if chan in (0x06, 0x07, 0x08, 0x09, 0x0a):
        lapdm = payload[2:] if acch else payload
        if len(lapdm) < 4:
            return None
        control, length = lapdm[1], lapdm[2] >> 2
        if control & 0x01 and control & 0x03 != 0x03:
            return 'LAPDm S frame'
        if control & 0x03 == 0x03:
            # SABM and UA carry the first L3 message during contention resolution.
            kind = {0x03: 'UI', 0x2f: 'SABM', 0x63: 'UA', 0x43: 'DISC', 0x0f: 'DM'}.get(control & 0xef, 'U')
            if length == 0:
                return f'LAPDm {kind}'
            return f'LAPDm {kind} [{l3_name(lapdm[3:3 + length])}]'
        return l3_name(lapdm[3:3 + length]) if length else None
    return None


def summary(path, messages):
    frames = Counter()
    msgs = Counter()
    arfcns = set()
    for gsmtap in read_pcap(path):
        if len(gsmtap) < 16:
            continue
        hlen = gsmtap[1] * 4
        gtype, ts, arfcn = gsmtap[2], gsmtap[3], struct.unpack_from('!H', gsmtap, 4)[0]
        sub = gsmtap[12]
        direction = 'UL' if arfcn & UPLINK else 'DL'
        arfcns.add(arfcn & 0x3fff)
        acch = bool(sub & ACCH)
        chan = CHANNELS.get(sub & 0x7f, hex(sub & 0x7f))
        if acch:
            chan = 'SACCH(' + chan + ')'
        if gtype != 0x01:
            chan = TYPES.get(gtype, hex(gtype)) + ' ' + chan
        frames[(chan, direction, ts)] += 1
        if messages and gtype == 0x01:
            name = message(sub & 0x7f, acch, gsmtap[hlen:])
            if name:
                msgs[(chan.split('(')[0] if not acch else 'SACCH', direction, name)] += 1
    print(f'ARFCNs: {sorted(arfcns)}')
    print(f'{"channel":24} {"dir":3} {"TS":>2} {"frames":>7}')
    for (chan, direction, ts), n in sorted(frames.items()):
        print(f'{chan:24} {direction:3} {ts:2} {n:7}')
    if messages:
        print(f'\n{"channel":10} {"dir":3} {"message":42} {"count":>6}')
        for (chan, direction, name), n in sorted(msgs.items()):
            print(f'{chan:10} {direction:3} {name:42} {n:6}')


def read_pcap_times(path):
    with open(path, 'rb') as f:
        data = f.read()
    pos = 24
    while pos + 16 <= len(data):
        sec, usec, incl = struct.unpack_from('<III', data, pos)[:3]
        yield sec + usec / 1e6, data[pos + 16:pos + 16 + incl]
        pos += 16 + incl


# CS-2/3/4 have a final partial octet outside the RLC byte stream.
RLC_BYTES = {23: 23, 34: 33, 40: 39, 54: 53}
XID_NAMES = {0: 'Version', 1: 'IOV-UI', 2: 'IOV-I', 3: 'T200', 4: 'N200', 5: 'N201-U',
             6: 'N201-I', 7: 'mD', 8: 'mU', 9: 'kD', 10: 'kU', 11: 'L3', 12: 'Reset'}


def uplink_llc_frames(path):
    """(time, frame) of every uplink LLC frame in GPRS RLC data blocks; retransmitted blocks are
    skipped, so a frame of a retransmitted TBF may appear twice."""
    seen, partial, t0 = set(), {}, None
    for t, g in gsmtap_packets(path):
        t0 = t0 if t0 is not None else t
        if len(g) < 16 or g[12] != 0x0d or not struct.unpack_from('!H', g, 4)[0] & UPLINK:
            continue
        p = g[g[1] * 4:]
        if len(p) not in RLC_BYTES or p[0] >> 6:
            continue
        p = p[:RLC_BYTES[len(p)]]
        # A multislot TBF can span timeslots. Separate cells and uplink TFIs.
        key = (g[4:6], (p[1] >> 1) & 31)
        if (key, p) in seen:
            continue
        seen.add((key, p))
        llc = partial.pop(key, b'')
        countdown, tlli, ext, off, lis = (p[0] >> 2) & 15, p[1] & 1, p[2] & 1, 3, []
        while not ext and off < len(p):
            lis.append((p[off] >> 2, (p[off] >> 1) & 1))
            ext = p[off] & 1
            off += 1
        if tlli:
            off += 4
        if not ext or off + sum(li for li, _ in lis) > len(p):
            continue
        if not lis:
            llc += p[off:]
        for i, (li, more) in enumerate(lis):
            if li == 0:
                llc += p[off:]
                break
            llc += p[off:off + li]
            off += li
            yield t - t0, llc
            llc = b''
            if not more:
                break
            if i == len(lis) - 1:
                llc += p[off:]
        if countdown == 0 and llc:
            yield t - t0, llc
        elif llc:
            partial[key] = llc


def llc(path):
    for t, fr in uplink_llc_frames(path):
        if len(fr) < 5:
            continue
        sapi, control = fr[0] & 0x0f, fr[1]
        kind = 'UI' if control & 0xe0 == 0xc0 else 'XID' if control & 0xef == 0xeb else hex(control)
        params = ''
        if kind == 'XID':
            x, i, out = fr[2:-3], 0, []
            while i < len(x):
                typ, length = (x[i] >> 2) & 0x1f, x[i] & 3
                i += 1
                if x[i - 1] & 0x80:
                    length = ((x[i - 1] & 3) << 6) | (x[i] >> 2)
                    i += 1
                value = x[i:i + length]
                shown = int.from_bytes(value, 'big') if typ in (3, 4, 5, 6, 7, 8, 9, 10) else value.hex()
                out.append(f'{XID_NAMES.get(typ, typ)}={shown}')
                i += length
            params = ' ' + ' '.join(out)
        print(f'{t:8.2f} SAPI {sapi:2} {kind:4} {len(fr):5} bytes{params}')


TCP_FLAGS = {0x02: 'SYN', 0x12: 'SYN,ACK', 0x10: 'ACK', 0x18: 'PSH,ACK', 0x11: 'FIN,ACK',
             0x19: 'FIN,PSH,ACK', 0x04: 'RST', 0x14: 'RST,ACK'}


def ip(path):
    t0 = None
    for t, f in read_pcap_times(path):
        t0 = t0 if t0 is not None else t
        if struct.unpack_from('!H', f, 12)[0] != 0x0800:
            print(f'{t - t0:8.2f} ethertype {struct.unpack_from("!H", f, 12)[0]:#06x}')
            continue
        pkt = f[14:]
        hl, proto = (pkt[0] & 15) * 4, pkt[9]
        src, dst = socket.inet_ntoa(pkt[12:16]), socket.inet_ntoa(pkt[16:20])
        if proto in (6, 17):
            sp, dp = struct.unpack_from('!HH', pkt, hl)
            what = TCP_FLAGS.get(pkt[hl + 13], hex(pkt[hl + 13])) if proto == 6 else 'UDP'
            print(f'{t - t0:8.2f} {src}:{sp} > {dst}:{dp} {what} {len(pkt)} bytes')
        else:
            print(f'{t - t0:8.2f} {src} > {dst} proto {proto} {len(pkt)} bytes')


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('capture')
    p.add_argument('out')
    p.add_argument('--port', type=int, default=GSMTAP_PORT)
    p.add_argument('--seconds', type=float)
    p.add_argument('--pidfile')
    p = sub.add_parser('summary')
    p.add_argument('pcap')
    p.add_argument('--messages', action='store_true')
    p = sub.add_parser('mux', help='possible downlink slot reuse in a loopback trxmux capture')
    p.add_argument('pcap')
    p.add_argument('--tn', type=int, choices=range(8), required=True)
    p.add_argument('--port', type=int, default=5750)
    for cmd in ('llc', 'ip'):
        sub.add_parser(cmd).add_argument('pcap')
    a = ap.parse_args()
    if a.cmd == 'capture':
        capture(a.out, a.port, a.seconds, a.pidfile)
    elif a.cmd == 'summary':
        summary(a.pcap, a.messages)
    elif a.cmd == 'mux':
        print('client_port,tn,earlier_fn,later_fn,previous_complete,next_complete,gap_ms')
        for client, old, new, prev, following, ms in mux_reuse(a.pcap, a.tn, a.port):
            print(f'{client},{a.tn},{old},{new},{prev},{following},{ms:.3f}')
    elif a.cmd == 'llc':
        llc(a.pcap)
    else:
        ip(a.pcap)
    return 0


if __name__ == '__main__':
    sys.exit(main())
