# SPDX-License-Identifier: MIT
"""GSM tooling: emu.py's network and SIM options, gsmtap.py's parsers on synthetic frames, and
gsmnet.py's config rendering on synthetic templates (the bts project's own are not in FW89)."""
import contextlib
import ctypes.util
import math
import random
import io
import struct
import socket
import sqlite3
from unittest.mock import patch
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tools'))
from siegsm_paths import ROOT, SIEGSM  # noqa: E402
sys.path.insert(0, str(ROOT / 'tools' / 'emu'))
sys.path.insert(0, str(SIEGSM / 'tools' / 'gsmnet'))
sys.path.insert(0, str(SIEGSM / 'test' / 'emu'))

if (ROOT / 'tools/emu/emu.py').is_file():
    import emu  # noqa: E402
else:
    emu = None
import gsmnet  # noqa: E402
import gsmnet_sms  # noqa: E402
import gsmnet_pair as pair  # noqa: E402
import gsmnet_call  # noqa: E402
import gsmnet_audio  # noqa: E402
import gsmnet_cbch  # noqa: E402
import gsmnet_access  # noqa: E402
import gsmnet_mncc as mncc  # noqa: E402
import gsmtap  # noqa: E402
import stock_check  # noqa: E402


def gsmtap_frame(sub, payload, arfcn=512, uplink=False, ts=0):
    arfcn |= gsmtap.UPLINK if uplink else 0
    header = struct.pack('!BBBBHbbIBBBB', 2, 4, 0x01, ts, arfcn, 0, 0, 0, sub, 0, 0, 0)
    return header + payload


def write_pcap(path, datagrams):
    with open(path, 'wb') as f:
        f.write(gsmtap.pcap_header())
        for i, d in enumerate(datagrams):
            frame = gsmtap.wrap(d, ('127.0.0.1', 40000))
            f.write(struct.pack('<IIII', 1000 + i, 0, len(frame), len(frame)) + frame)


def rlc_ul_block(bsn, data, lis=(), countdown=15):
    """CS-1 uplink RLC data block: 3-byte header, length indicators, data, padded to 23 bytes."""
    header = bytes([countdown << 2, 0, (bsn << 1) | (0 if lis else 1)])
    octets = bytes((li << 2) | (more << 1) | (1 if i == len(lis) - 1 else 0)
                   for i, (li, more) in enumerate(lis))
    block = header + octets + data
    return block + b'\x2b' * (23 - len(block))


class Supervisor(unittest.TestCase):
    def test_sctp_without_listener(self):
        with patch.object(gsmnet, 'read_pid', return_value=None), patch.object(socket, 'socket') as sock:
            probe = sock.return_value.__enter__.return_value
            probe.listen.side_effect = OSError(38, 'Function not implemented')
            with self.assertRaisesRegex(gsmnet.NetError, 'OsmoMSC requires SCTP'):
                gsmnet.start({})
            probe.bind.assert_called_once_with(('127.0.0.1', 0))

    def test_missing_sctp_preserves_logs(self):
        with patch.object(gsmnet, 'read_pid', return_value=None), \
                patch.object(socket, 'socket', side_effect=OSError(93, 'Protocol not supported')), \
                patch.object(gsmnet.shutil, 'rmtree') as remove:
            with self.assertRaisesRegex(gsmnet.NetError, 'OsmoMSC requires SCTP'):
                gsmnet.start({})
            remove.assert_not_called()

    @unittest.skipUnless(sys.platform.startswith('linux'), "requires procfs")
    def test_ignore_reused_pid(self):
        import os
        self.assertFalse(gsmnet.alive(os.getpid()))
        self.assertFalse(gsmnet.alive(-1))


class PacketAccess(unittest.TestCase):
    def test_pacch_preconditions(self):
        traffic = 'gprs pdch tn 2\ngprs downlink tbf tn 2 ul=04 dl=04\n'
        registered = 'telephony: registered 001-01\n' + traffic
        self.assertTrue(gsmnet_access.pageable(registered))
        for tail in ('telephony: unregistered 001-01', 'gprs pdch released',
                     'gprs uplink tbf tn 2 ul=04 dl=00'):
            self.assertFalse(gsmnet_access.pageable(registered + tail))
        self.assertFalse(gsmnet_access.pageable(traffic))

    def test_pacch_response(self):
        answer = 'PACCH match=1\ntelephony: PACCH RR result 0 age 95 ms\ntelephony: rach fn 123 ra 01'
        self.assertEqual(gsmnet_access.paging_count('paging_resp:accepted:    17 (0/s)'), 17)
        with self.assertRaises(gsmnet_access.Failure):
            gsmnet_access.paging_count('paging_resp:rejected: 2')
        self.assertTrue(gsmnet_access.answered_page(answer, 2, 3))
        for log in ('telephony: rach fn 123 ra 01', 'gprs pdch tn 3\n' + answer,
                    answer.replace('result 0', 'result -1'), answer.replace('match=1', 'match=0'),
                    answer.replace('ra 01', 'dropped: access ended'), answer.splitlines()[0]):
            self.assertFalse(gsmnet_access.answered_page(log, 2, 3))
        for count in (2, 4):
            self.assertFalse(gsmnet_access.answered_page(answer, 2, count))

    def test_serving_cell(self):
        sync = 'telephony: fbsb {} fn=103 result={} try=0\n'
        log = sync.format(517, 0) + sync.format(512, 3)
        self.assertEqual(gsmnet_access.serving_cell(log), 1)
        self.assertEqual(gsmnet_access.serving_cell(log + sync.format(512, 0)), 0)
        self.assertIsNone(gsmnet_access.serving_cell(sync.format(517, 3)))

    def test_downlink(self):
        log = ('(one phase packet access)\nGot downlink MS class 1/0\n'
               'TBF(DL:TFI-0-0-0:G:IMSI-1001:TLLI-123) Allocated: trx = 0, ul_slots = 10, dl_slots = 10\n')
        phone = 'gprs downlink tbf tn 4 ul=10 dl=10'
        self.assertIn('TN4 mask 10', gsmnet_access.downlink(log, '1001', phone))
        self.assertIsNone(gsmnet_access.downlink(log, '1000', phone))
        self.assertIsNone(gsmnet_access.downlink(log.replace('one phase', 'two phase'), '1001', phone))
        self.assertIsNone(gsmnet_access.downlink(log, '1001', phone.replace('dl=10', 'dl=04')))
        with self.assertRaises(gsmnet_access.Failure):
            gsmnet_access.downlink(log.replace('1/0', '0/0'), '1001', phone)
        with self.assertRaises(gsmnet_access.Failure):
            gsmnet_access.downlink(log, '1001', phone.replace('tn 4', 'tn 5'))
        wide = gsmnet_access.downlink(log.replace('dl_slots = 10', 'dl_slots = 3c'),
                                      '1001', phone.replace('dl=10', 'dl=3c'))
        self.assertIn('exceeds class 1', wide)

    def test_grant(self):
        pcu = ('Allocated a single block at SBFn=4576 TRX=0 TS=7\n'
               '(ts=7) FN=4576 PKT RESOURCE REQ: on SBA\n'
               'Slot Allocation decision for class 1\nAllocated: TBF ul_slots = 04\n'
               'Scheduled UL Assignment polling on PACCH (FN=4619, TS=7)\n'
               'FN=4619 Rx Packet Control Ack (reason=UL_ASS)\n')
        log = ('rach fn 2481 ra 79\nrach fn 2554 ra 7c\npacket assignment fn 2556 tn 7 ref 790c2b\n'
               'gprs ul block cnf fn 4576 tn 7\ngprs uplink tbf tn 2 ul=04 dl=00\n')
        self.assertEqual(gsmnet_access.access_assignment(log, '7'), ('2481', '2556', '790c2b'))
        for missing in ('790c2a', '790c2b\ngprs pdch released'):
            self.assertIsNone(gsmnet_access.allocation(log.replace('790c2b', missing), pcu))
        self.assertIsNone(gsmnet_access.access_assignment(log, '6'))
        self.assertIn('TN2 mask 04, ACK FN 4619', gsmnet_access.allocation(log, pcu))
        for lost in ('4618 Rx', '4619 Timeout', '4619 PKT RESOURCE REQ: FN=4619 Rx'):
            self.assertIsNone(gsmnet_access.allocation(log, pcu.replace('4619 Rx', lost)))
        self.assertIsNone(gsmnet_access.allocation(log, pcu.replace('TS=7)', 'TS=2)')))
        self.assertIsNone(gsmnet_access.allocation(log.replace('4576', '4580'), pcu))
        self.assertIn('4576/TN7', gsmnet_access.access_trace('', pcu))
        with self.assertRaises(gsmnet_access.Failure):
            gsmnet_access.allocation(log, pcu.replace('04', '0c'))


class HandsetAudio(unittest.TestCase):
    def test_mic_loop_and_far_end_detection(self):
        with tempfile.TemporaryDirectory() as folder:
            pcm = Path(folder, 'mic.pcm')
            wav = Path(folder, 'audio.wav')
            gsmnet_audio.microphone(pcm, 'el71')
            data = pcm.read_bytes()
            self.assertEqual(len(data), 48000)
            self.assertEqual(data[24000:], bytes(24000))
            # Stereo 48 kHz with blank lengths as in a capture still in progress.
            header = struct.pack('<4sI8sIHHIIHH4sI', b'RIFF', 0, b'WAVEfmt ', 16,
                                 1, 2, 48000, 192000, 4, 16, b'data', 0)
            loop = b''.join(data[i:i+2] * 12 for i in range(0, len(data), 2))
            wav.write_bytes(header + loop * 2)
            end = wav.stat().st_size
            quiet, active = gsmnet_audio.levels(wav, 44, end, 'el71')
            self.assertLess(quiet, 1)
            self.assertGreater(active, 8000)
            self.assertLess(gsmnet_audio.levels(wav, 44, end, 's75')[1], 1)
            with self.assertRaises(ValueError):
                gsmnet_audio.levels(wav, 44, 44 + len(loop), 'el71')


@unittest.skipIf(emu is None, "requires FW89 emulator driver")
class EmuOptions(unittest.TestCase):
    def test_gsm_modes(self):
        self.assertEqual(emu.gsm_args(), [])
        self.assertEqual(emu.gsm_args('cell', 600, False, '127.0.0.1'),
                         ['--gsm-arfcn', '600', '--gsm-gsmtap', '127.0.0.1'])
        self.assertEqual(emu.gsm_args('off'), ['--gsm-off'])
        self.assertEqual(emu.gsm_args('trxmux'), ['--gsm-trxmux', '127.0.0.1:5750'])
        self.assertEqual(emu.gsm_args('trxmux:10.0.0.1:6000'), ['--gsm-trxmux', '10.0.0.1:6000'])
        self.assertEqual(emu.gsm_args('osmotrx:127.0.0.1:5700'),
                         ['--gsm-osmotrx', '127.0.0.1:5700'])

    def test_gsm_rejects(self):
        for bad in (('osmotrx',), ('foo',), ('trxmux', 512), ('off', None, False, 'h')):
            with self.assertRaises(emu.EmuError):
                emu.gsm_args(*bad)

    def test_sim(self):
        self.assertEqual(emu.sim_args(), [])
        args = emu.sim_args(imsi='001010000001001', pin1='1234', storage='x.json')
        self.assertEqual(args[:4], ['--sim-imsi', '001010000001001', '--sim-pin1', '1234'])
        self.assertEqual(args[4], '--sim-storage')
        self.assertTrue(Path(args[5]).is_absolute())


class MuxTiming(unittest.TestCase):
    def capture(self, events):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'mux.pcap'
            with path.open('wb') as f:
                f.write(gsmtap.pcap_header()[:20] + struct.pack('<I', 1))
                for i, (client, tn, fn) in enumerate(events):
                    if tn is None:
                        src, dst = client, 5750
                        msg = b'F' + struct.pack('!I', fn)
                    else:
                        src, dst = 5750, client
                        msg = b'D' + struct.pack('!BI', 0x10 | tn, fn) + bytes(149)
                    data = bytearray(gsmtap.wrap(msg, ('127.0.0.1', src)))
                    struct.pack_into('!H', data, 22, dst)
                    frame = bytes(12) + b'\x08\x00' + data
                    f.write(struct.pack('<IIII', i, 0, len(frame), len(frame)) + frame)
            self.assertEqual(list(gsmtap.read_pcap(path)), [])
            return list(gsmtap.mux_reuse(path, 2))

    def test_wrap(self):
        end = gsmtap.HYPERFRAME
        events = [(4000, None, end-3), (4000, 2, end-1), (4000, 2, 63),
                  (4000, None, end-3), (4000, None, end-4), (4000, None, 0)]
        self.assertEqual(self.capture(events), [(4000, end-1, 63, end-3, 0, 5000)])

    def test_scope(self):
        events = [(4000, None, 1), (4001, None, 1), (4000, 2, 10), (4001, 2, 74),
                  (4000, 3, 74), (4000, None, 10), (4000, 2, 74), (4000, None, 11),
                  (4000, 2, 138), (4001, None, 12)]
        self.assertEqual(self.capture(events), [])

    def test_invalid_frame(self):
        events = [(4000, None, 1), (4000, 2, 5), (4000, 2, gsmtap.HYPERFRAME+69),
                  (4000, None, 2)]
        self.assertEqual(self.capture(events), [])


class Gsmtap(unittest.TestCase):
    def test_summary_names_messages(self):
        si3 = bytes([0x49, 0x06, 0x1b]) + b'\x2b' * 20
        sabm_lu = bytes([0x01, 0x3f, (3 << 2) | 1, 0x05, 0x08, 0x70]) + b'\x2b' * 17
        ua = bytes([0x01, 0x73, (3 << 2) | 1, 0x05, 0x08, 0x70]) + b'\x2b' * 17
        reject = bytes([0x01, 0x00, (3 << 2) | 1, 0x05, 0x22, 0x20]) + b'\x2b' * 17
        with tempfile.TemporaryDirectory() as d:
            pcap = Path(d) / 'a.pcap'
            write_pcap(pcap, [gsmtap_frame(0x01, si3),
                              gsmtap_frame(0x07, sabm_lu, uplink=True),
                              gsmtap_frame(0x07, ua),
                              gsmtap_frame(0x07, reject)])
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                gsmtap.summary(pcap, True)
        text = out.getvalue()
        self.assertIn('RR SI3', text)
        self.assertIn('LAPDm SABM [MM Location Updating Request]', text)
        self.assertIn('LAPDm UA [MM Location Updating Request]', text)
        self.assertIn('MM CM Service Reject', text)

    def test_external_gprs_coding_and_padding(self):
        with tempfile.TemporaryDirectory() as tmp:
            pcap = Path(tmp) / 'bts.pcap'
            for size, usable in [(23, 23), (34, 33), (40, 39), (54, 53)]:
                with self.subTest(size=size), pcap.open('wb') as f:
                    f.write(gsmtap.pcap_header()[:20] + struct.pack('<I', 1))
                    first = bytes(range(usable - 7))
                    block = b'\x04\x01\x01' + bytes(4) + first + b'\xee' * (size - usable)
                    last = (b'\x00\x00\x02\x0d' + b'end').ljust(size, b'\x2b')
                    for data in [block, block, last]:
                        tap = gsmtap_frame(0x0d, data, uplink=True, ts=7)
                        frame = bytes(12) + b'\x08\x00' + gsmtap.wrap(tap, ('127.0.0.1', 40000))
                        f.write(struct.pack('<IIII', 1, 0, len(frame), len(frame)) + frame)
                    f.flush()
                    self.assertEqual(len(list(gsmtap.read_pcap(pcap))), 3)
                    self.assertEqual([d for _, d in gsmtap.uplink_llc_frames(pcap)], [first + b'end'])

    def test_interleaved_cells(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'cells.pcap'
            blocks = [(512, rlc_ul_block(0, b'a' * 20)), (517, rlc_ul_block(0, b'b' * 20))]
            last = rlc_ul_block(1, b'z', lis=[(1, 0)], countdown=0)
            blocks.extend([(517, last), (512, last)])
            write_pcap(path, [gsmtap_frame(0x0d, b, arfcn=a, uplink=True) for a, b in blocks])
            self.assertEqual([d for _, d in gsmtap.uplink_llc_frames(path)],
                             [b'b' * 20 + b'z', b'a' * 20 + b'z'])

    def test_uplink_llc_reassembly_and_xid(self):
        xid = bytes([0x03, 0xfb, 0x16, 0x05, 0xf0, 0xaa, 0xbb, 0xcc])
        big = bytes([0x03, 0xc0, 0x05]) + bytes(range(30))
        blocks = [rlc_ul_block(0, xid + big[:11], lis=[(len(xid), 1)]),
                  rlc_ul_block(1, big[11:31]),
                  rlc_ul_block(2, big[31:], lis=[(len(big) - 31, 0)], countdown=0)]
        with tempfile.TemporaryDirectory() as d:
            pcap = Path(d) / 'b.pcap'
            write_pcap(pcap, [gsmtap_frame(0x0d, b, uplink=True, ts=7) for b in blocks])
            frames = [f for _, f in gsmtap.uplink_llc_frames(pcap)]
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                gsmtap.llc(pcap)
        self.assertEqual(frames, [xid, big])
        self.assertIn('XID', out.getvalue())
        self.assertIn('N201-U=1520', out.getvalue())


TEMPLATES = {
    'osmo-bsc-bts.cfg': ' bts @CELL@\n  base_station_id_code 0\n  gprs mode gprs\n  trx 0\n   arfcn @ARFCN@\n'
                        '   timeslot 0\n    phys_chan_config CCCH+SDCCH4\n'
                        '   timeslot 1\n    phys_chan_config SDCCH8+CBCH\n'
                        '   timeslot 2\n    phys_chan_config DYNAMIC/OSMOCOM\n'
                        '   timeslot 3\n    phys_chan_config DYNAMIC/OSMOCOM\n',
    'osmo-bsc.cfg': 'network\n network country code @OPERATOR_MCC@\n@BTS@\nmsc 0\n codec-list fr1\n',
    'osmo-msc.cfg': 'network\n authentication optional\n encryption a5 0\nsmsc\n',
    'osmo-sgsn.cfg': 'sgsn\n@AUTH@\n',
    'osmo-ggsn.cfg': 'ggsn ggsn0\n gtp state-dir /tmp\n',
    'osmo-bts-trx.cfg': 'phy 0\n osmotrx base-port local @TRX_LOCAL_PORT@\nbts 0\n'
                        ' pcu-socket /tmp/pcu_bts_@CELL@\n',
    'osmo-pcu.cfg': 'pcu\n pcu-socket /tmp/pcu_bts_@CELL@\n',
    'osmo-stp.cfg': 'cs7 instance 0\n', 'osmo-hlr.cfg': 'hlr\n', 'osmo-mgw.cfg': 'mgcp\n',
    'osmo-cbc.cfg': 'cbc\n',
}


class PairSetup(unittest.TestCase):
    def test_current_service(self):
        ok = 'telephony: registered 001-01 signal 4 number +123\r\n'
        lost = 'telephony: unregistered 001-01 signal 4 (registering)\r\n'
        self.assertTrue(pair.registered(lost + ok))
        self.assertFalse(pair.registered(ok + lost))
        self.assertFalse(pair.registered(ok.replace('signal 4', 'signal 0')))

    def test_subscriber(self):
        phone = pair.Phone('paired', 's75', '1001', None)
        ok = (f'    IMSI: {phone.imsi}\r\n    MSISDN: 1001\r\n    Flags: \r\n'
              '      IMSI detached:   false\r\n      Location conf. in HLR:  true\r\n'
              '      Conf. by radio contact:   true\r\n')
        self.assertIsNone(pair.vlr_problem(phone, ok))
        for text in ('% No subscriber found', ok.replace('1001', '1000'), ok.replace('false', 'true'),
                     ok + '    New TMSI: 01234567\r\n'):
            self.assertTrue(pair.vlr_problem(phone, text))

    def test_service_reports_both_phones(self):
        phones = (pair.Phone('paired', 'el71', '1000', None), pair.Phone('paired', 's75', '1001', None))
        logs = ['', 'telephony: registered 001-01 signal 4\n']
        with patch.object(pair, 'read', side_effect=logs), patch.object(pair, 'net') as query:
            query.return_value.returncode = 0
            query.return_value.stdout = '% No subscriber found'
            with contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(pair.Failure, 'el71: no current handset.*s75: missing subscriber'):
                    pair.await_service(phones, 0)

    def test_clear_after_alerting(self):
        phone = pair.Phone('paired', 'el71', '1000', None)
        active = 'telephony: call outgoing active 1001'
        ended = 'telephony: call ended (cause 18) 1001'
        log = 'telephony: call outgoing alerting 1001\r\n' + ended + '\r\n' + active
        with patch.object(pair, 'read', return_value=log), contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(pair.Failure, 'cause 18.*outgoing active'):
                phone.await_line(active)
            self.assertEqual(phone.await_line(r'telephony: call ended \(cause 18\) 1001').group(), ended)

    def test_early_clear(self):
        a = pair.Phone('paired', 'el71', '1000', None)
        b = pair.Phone('paired', 's75', '1001', None)
        with patch.object(pair, 'read', side_effect=['', 'telephony: call ended (cause 18) 1001\r\n']):
            with self.assertRaisesRegex(pair.Failure, 'cause 18.*before s75 rang'):
                b.await_line('telephony: call incoming', caller=a)


class SingleCall(unittest.TestCase):
    def setUp(self):
        self.endpoint = mncc.AnsweringEndpoint()
        self.sent = []
        self.endpoint.send = lambda kind, ref, *args: self.sent.append((kind, ref))

    def message(self, kind, ref=7, number=b'1001'):
        packet = bytearray(mncc.HELLO[2])
        struct.pack_into('=II', packet, 0, kind, ref)
        packet[120:124] = number
        self.endpoint.message(packet)

    def test_local_answer(self):
        self.message(mncc.SETUP_IND)
        self.assertEqual(self.sent, [(mncc.PROCEEDING, 7)])
        self.message(mncc.COMPLETE_IND)
        self.assertFalse(self.endpoint.connected.is_set())
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as mgw:
            mgw.bind(('127.0.0.1', 0))
            packet = bytearray(mncc.HELLO[2])
            struct.pack_into('=IIH', packet, 0, mncc.RTP_CREATE, 7, socket.AF_INET)
            struct.pack_into('!H', packet, 10, mgw.getsockname()[1])
            packet[12:16] = socket.inet_aton('127.0.0.1')
            self.addCleanup(self.endpoint.disconnect)
            self.endpoint.message(packet)
            self.assertEqual(next(iter(self.endpoint.media)).getpeername(), mgw.getsockname())
        self.assertEqual(self.sent, [(mncc.PROCEEDING, 7), (mncc.RTP_CONNECT, 7),
                                     (mncc.ALERT_REQ, 7), (mncc.SETUP_RSP, 7)])
        self.message(mncc.COMPLETE_IND, 8)
        self.assertFalse(self.endpoint.connected.is_set())
        self.message(mncc.COMPLETE_IND)
        self.assertTrue(self.endpoint.connected.is_set())
        self.message(mncc.DISC_IND)
        self.assertEqual(self.sent[-1], (mncc.REL_REQ, 7))
        self.assertFalse(self.endpoint.released.is_set())
        self.message(mncc.REL_CNF)
        self.assertTrue(self.endpoint.released.is_set())

    def test_wrong_destination(self):
        with self.assertRaises(ValueError):
            self.message(mncc.SETUP_IND, number=b'1002')
        self.assertFalse(self.sent)

    def test_failed_call(self):
        self.message(mncc.SETUP_IND)
        self.message(mncc.REJ_IND)
        with patch.object(gsmnet_call, 'read', return_value='telephony: call outgoing active 1001'):
            self.assertFalse(gsmnet_call.wait_call(None, 0, self.endpoint, 1))

    def test_assignment_result(self):
        error = 'Assignment done in unexpected CC state: 0'
        success = 'Assignment Complete: RAN: GSM, CN: GSM'
        self.assertFalse(gsmnet_call.assignment_complete(error))
        self.assertFalse(gsmnet_call.assignment_complete(success + '\n' + error))
        self.assertTrue(gsmnet_call.assignment_complete(success))

    def test_registration_after_teardown(self):
        registration = 'telephony: registered 001-01 signal 4\n'
        end = 'telephony: tch end facch=3/3 sacch=1/1 bad=0\n'
        idle = 'DMM INFO new state wait for network command -> MM IDLE, normal service\n'
        previous = registration + end + idle
        start = len(previous)
        self.assertFalse(gsmnet_call.returned_to_idle(previous + idle, start))
        self.assertFalse(gsmnet_call.returned_to_idle(previous + end, start))
        complete = previous + end + idle
        self.assertTrue(gsmnet_call.returned_to_idle(complete, start))
        named = 'telephony: registered Some Network signal 4 number 1\n'
        self.assertTrue(gsmnet_call.returned_to_idle(complete + named, start))
        for last in ('unregistered 001-01 signal 4 (registering)', 'registered 001-01 signal 0'):
            self.assertFalse(gsmnet_call.returned_to_idle(complete + f'telephony: {last}\n', start))


class CallMedia(unittest.TestCase):
    def test_dtmf_detector(self):
        # Include a lone row tone, which must not be recognized as a key.
        header = struct.pack('<4sI8sIHHIIHH4sI', b'RIFF', 0, b'WAVEfmt ', 16,
                             1, 2, 48000, 192000, 4, 16, b'data', 0)

        rng = random.Random(2)

        def sound(*frequencies, volume=4000, noise=0):
            buf = bytearray()
            for i in range(4800):
                x = sum(volume * math.sin(2 * math.pi * f * i / 48000) for f in frequencies)
                x = round(x) + rng.randint(-noise, noise)
                buf += struct.pack('<hh', x, x)
            return buf + bytes(19200)

        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / 'tones.wav'
            prefix = header + sound(697) + sound(770, 1209) + sound(697, 1477) + sound(noise=1200)
            for gain in (4000, 25):
                path.write_bytes(prefix + sound(697, 1209, volume=gain, noise=4)
                                 + sound(697, 1336, volume=gain, noise=4))
                self.assertEqual(gsmnet_audio.dtmf(path, 44, len(prefix)), '')
                self.assertEqual(gsmnet_audio.dtmf(path, 44, path.stat().st_size), '12')

    def test_waiting_offer(self):
        control = mncc.Controller()
        sent = []
        control.send = lambda *args: sent.append(args)
        with self.assertRaises(ValueError):
            control.offer_waiting()

        def message(kind, ref):
            packet = bytearray(mncc.HELLO[2])
            struct.pack_into('=II', packet, 0, kind, ref)
            packet[120:125] = b'1000\0'
            packet[172:177] = b'1001\0'
            control.message(packet)

        message(mncc.SETUP_IND, 1)
        peer = control.other[1]
        control.offer_waiting()
        kind, first, packet = sent[-1]
        self.assertEqual(kind, mncc.SETUP_REQ)
        self.assertNotEqual(first, peer)
        self.assertEqual(packet[120:125], b'1000\0')
        self.assertEqual(packet[172:177], b'1002\0')
        self.assertEqual(control.setup[172:177], b'1001\0')
        self.assertEqual(packet[8] & 4, 4)
        with self.assertRaises(ValueError):
            control.offer_waiting()
        message(mncc.REJ_IND, first)
        self.assertTrue(control.released.is_set())
        self.assertFalse(control.answered)
        control.offer_waiting()
        second = control.waiting
        self.assertNotEqual(second, first)
        self.assertFalse(control.released.is_set())
        message(mncc.REL_IND, first)
        self.assertEqual(control.waiting, second)
        with self.assertRaises(ValueError):
            message(mncc.SETUP_CNF, second)
        message(mncc.HOLD_IND, peer)
        message(mncc.SETUP_CNF, second)
        self.assertTrue(control.answered)
        self.assertEqual(sent[-1], (mncc.COMPLETE_REQ, second))
        message(mncc.DISC_IND, second)
        self.assertEqual(sent[-1][:2], (mncc.REL_REQ, second))
        message(mncc.REL_CNF, second)
        self.assertTrue(control.released.is_set())
        message(mncc.RETRIEVE_IND, peer)
        self.assertEqual(sent[-1], (mncc.RETRIEVE_CNF, peer))
        self.assertEqual(control.other, {1: peer, peer: 1})

    @unittest.skipUnless(ctypes.util.find_library('gsm'), 'requires the GSM FR encoder')
    def test_conference(self):
        control = mncc.Controller()
        self.addCleanup(control.reset)
        sent = []
        control.send = lambda *args: sent.append(args)
        control.other = {1: 2, 2: 1}
        control.held, control.waiting, control.answered = 2, 3, True
        control.media = {socket.socket(): 1, socket.socket(): 2}
        packet = bytearray(mncc.HELLO[2])
        struct.pack_into('=III', packet, 0, mncc.FACILITY_IND, 3, 0x200)
        with self.assertRaises(ValueError):
            control.message(packet)
        struct.pack_into('=I8B', packet, 516, 8, 0xa1, 6, 2, 1, 42, 2, 1, 124)
        struct.pack_into('=I', packet, 4, 4)
        control.message(packet)
        self.assertFalse(sent)
        struct.pack_into('=I', packet, 4, 3)
        control.message(packet)
        self.assertEqual(sent[-1][:2], (mncc.FACILITY_REQ, 3))
        self.assertEqual(sent[-1][2][520:525], bytes([0xa2, 3, 2, 1, 42]))
        self.assertEqual(len(control.mixers), 2)
        source, mixer = control.mixers.values()
        for digit, column, other in [('1', 1209, 1336), ('2', 1336, 1209)]:
            samples = []
            for _ in range(10):
                output = mixer.frame(ord(digit), source.frame(0))
                samples.extend(v for v in source.decode(output) for _ in range(6))
            for tone in (697, column):
                self.assertGreater(gsmnet_audio.amplitude(samples, tone),
                                   4 * gsmnet_audio.amplitude(samples, other))
        control.leave_conference()
        self.assertEqual(sent[-1][:2], (mncc.DISC_REQ, 3))
        struct.pack_into('=I', packet, 0, mncc.REL_IND)
        control.message(packet)
        self.assertFalse(control.mixers)
        self.assertTrue(control.released.is_set())
        self.assertEqual(control.other[1], 2)

    @unittest.skipUnless(ctypes.util.find_library('gsm'), 'requires libgsm')
    def test_connected_media(self):
        control = mncc.Controller()
        control.other = {1: 2, 2: 1}
        sent = []
        control.send = lambda *args: sent.append(args)
        control.encoder = mncc.Encoder()
        self.addCleanup(control.encoder.close)
        self.addCleanup(control.reset)
        endpoints = []
        packet = bytearray(mncc.HELLO[2])
        for ref in (1, 2):
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self.addCleanup(sock.close)
            sock.settimeout(1)
            sock.bind(('127.0.0.1', 0))
            endpoints.append(sock)
            struct.pack_into('=IIH', packet, 0, mncc.RTP_CREATE, ref, socket.AF_INET)
            struct.pack_into('!H', packet, 10, sock.getsockname()[1])
            packet[12:16] = socket.inet_aton('192.0.2.1')
            with self.assertRaises(ValueError):
                control.message(packet)
            packet[12:16] = socket.inet_aton('127.0.0.1')
            packet[144:155] = b'm=audio 123'
            control.message(packet)
            kind, leg, reply = sent.pop()
            self.assertEqual((kind, leg), (mncc.RTP_CONNECT, ref))
            port, = struct.unpack_from('!H', reply, 10)
            self.assertEqual(reply[144:].split(b'\0')[0], b'm=audio %d' % port)
            sock.connect(('127.0.0.1', port))

        data = bytes([0x80, 3]) + bytes(10) + bytes([0xd4]) + bytes(32)

        def relay():
            endpoints[0].send(data)
            control.relay(next(iter(control.media)))
            return endpoints[1].recv(2048)

        def command(kind, expected, key=0):
            msg = bytearray(mncc.HELLO[2])
            struct.pack_into('=II', msg, 0, kind, 1)
            struct.pack_into('=I', msg, 800, key)
            control.message(msg)
            self.assertEqual(sent.pop()[:2], (expected, 1))

        self.assertEqual(relay(), data)
        command(mncc.HOLD_IND, mncc.HOLD_CNF)
        silence = relay()
        self.assertNotEqual(silence, data)
        command(mncc.RETRIEVE_IND, mncc.RETRIEVE_CNF)
        self.assertEqual(relay(), data)
        command(mncc.START_IND, mncc.START_RSP, ord('1'))
        mark = relay()
        self.assertEqual(len(mark), 45)
        self.assertEqual(mark[:12], data[:12])
        self.assertNotIn(mark, [data, silence])
        command(mncc.STOP_IND, mncc.STOP_RSP)
        self.assertEqual(relay(), data)
        self.assertEqual((control.frames, control.muted, control.tones), (5, 1, 1))


class SmsDelivery(unittest.TestCase):
    def test_release_to_idle(self):
        release = "Received 'RR_REL_IND' from RR in state MM connection active (sapi 3)\r\n"
        registered = 'telephony: registered 001-01 signal 4\n'
        for state in ('wait for network command', 'MM connection active'):
            idle = f'DMM INFO new state {state} -> MM IDLE, normal service\n'
            self.assertRegex(release + 'another line\n' + idle, gsmnet_sms.SMS_RELEASE)
            self.assertNotRegex(release + idle.replace('normal', 'limited'), gsmnet_sms.SMS_RELEASE)
        retry = release + registered + release.replace('RR_REL_IND', 'RR_EST_IND')
        self.assertNotRegex(retry, gsmnet_sms.SMS_RELEASE)
        self.assertNotRegex(retry + release, gsmnet_sms.SMS_RELEASE)
        self.assertRegex(retry + release + registered, gsmnet_sms.SMS_RELEASE)
        self.assertRegex(release + registered, gsmnet_sms.SMS_RELEASE)
        self.assertNotRegex(registered + release, gsmnet_sms.SMS_RELEASE)
        self.assertNotRegex(release.replace('sapi 3', 'sapi 0') + registered, gsmnet_sms.SMS_RELEASE)

    def test_acknowledged(self):
        with tempfile.TemporaryDirectory() as d, patch.object(gsmnet_sms, 'SMS_DB', Path(d) / 'sms.db'):
            conn = sqlite3.connect(gsmnet_sms.SMS_DB)
            self.addCleanup(conn.close)
            conn.execute('CREATE TABLE SMS(id INTEGER PRIMARY KEY, sent TEXT, status_rep_req, '
                         'msg_ref, src_addr, dest_addr, is_report)')
            insert = 'INSERT INTO SMS VALUES(NULL, ?, 1, ?, ?, ?, ?)'
            conn.execute(insert, ('old', 7, 'FWTEST', '1001', 0))
            conn.commit()
            after = gsmnet_sms.watermark()
            conn.executemany(insert, [('ok', 7, 'FWTEST', '1001', 0),
                                      ('ok', 7, 'FWTEST', '1001', 1),
                                      ('ok', 7, 'FWTEST', '1000', 0),
                                      ('ok', 7, '1000', '1001', 0),
                                      (None, 8, 'FWTEST', '1001', 0)])
            conn.commit()

            def check():
                return gsmnet_sms.acknowledged(after, 'FWTEST', '1001', 2, timeout=0)

            self.assertRaises(gsmnet_sms.Failure, check)
            conn.execute("UPDATE SMS SET sent='ok' WHERE msg_ref=8")
            conn.commit()
            self.assertEqual([row[3] for row in check()], [7, 8])
            conn.execute(insert, ('again', 8, 'FWTEST', '1001', 0))
            conn.commit()
            self.assertRaises(gsmnet_sms.Failure, check)


class Render(unittest.TestCase):
    def render(self, **opts):
        base = {'cells': 2, 'a5': '0', 'codecs': ['fr'], 'egprs': False, 'gprs_ciphering': True,
                'auth_required': False, 'trxmux_port': 5750}
        with tempfile.TemporaryDirectory() as d:
            bts = Path(d) / 'bts'
            (bts / 'config').mkdir(parents=True)
            for name, text in TEMPLATES.items():
                (bts / 'config' / name).write_text(text)
            saved, gsmnet.BTS = gsmnet.BTS, bts
            try:
                run = Path(d) / 'run'
                argv = gsmnet.render(base | opts, run)
                cfg = {p.stem: p.read_text().replace(str(run), 'RUN')
                       for p in (run / 'cfg').iterdir()}
            finally:
                gsmnet.BTS = saved
        return argv, cfg

    def test_defaults(self):
        argv, cfg = self.render()
        self.assertIn('smsc\n database delete-delivered 0\n', cfg['msc'])
        self.assertIn('arfcn 512', cfg['bsc'])
        self.assertIn('arfcn 517', cfg['bsc'])
        self.assertIn('codec-list fr1', cfg['bsc'])
        self.assertIn('encryption a5 0\n', cfg['msc'])
        self.assertIn('encryption gea 0 3', cfg['sgsn'])
        self.assertIn('pcu-socket RUN/pcu_bts_1', cfg['bts1'])
        self.assertIn('pcu-socket RUN/pcu_bts_1', cfg['pcu1'])
        self.assertIn('state-dir RUN', cfg['ggsn'])
        self.assertIn('base-port local 6709', cfg['bts1'])
        self.assertEqual(gsmnet.element_order(argv)[:3], ['stp', 'hlr', 'mgw'])
        self.assertIn('--cells', argv['trxmux'])

    def test_bsic(self):
        for code in (0, 47, 63):
            _, cfg = self.render(bsic=code)
            self.assertEqual(cfg['bsc'].count(f'  base_station_id_code {code}\n'), 2)

    def test_fixed_half_rate(self):
        for fixed in (False, True):
            _, cfg = self.render(fixed_hr=fixed, codecs=['hr'])
            self.assertEqual(cfg['bsc'].count('phys_chan_config TCH/H'), 2 if fixed else 0)
            self.assertEqual(cfg['bsc'].count('phys_chan_config DYNAMIC/OSMOCOM'), 2 if fixed else 4)
            self.assertIn('codec-list hr1', cfg['bsc'])

    def test_cbch_timeslot(self):
        for tn in range(1, 4):
            _, cfg = self.render(cbch_tn=tn)
            self.assertEqual(cfg['bsc'].count('+CBCH'), 2)
            self.assertEqual(cfg['bsc'].count(f'timeslot {tn}\n    phys_chan_config SDCCH8+CBCH'), 2)

    def test_unreserved_cbch(self):
        for enabled in (False, True):
            _, cfg = self.render(cbch_unreserved=enabled)
            for setting in ('bs-ag-blks-res 0', 'bs-pa-mfrms 9'):
                self.assertEqual(cfg['bsc'].count('  channel-description ' + setting + '\n'),
                                 2 if enabled else 0)
        for suffix, phase in (('000', 0), ('001', 1), ('025', 0)):
            log = f"telephony: cbch fn {51 * phase + 8} crc 2 header ff"
            with self.assertRaises(gsmnet_cbch.Failure):
                gsmnet_cbch.check_paging(log, suffix)
            gsmnet_cbch.check_paging("telephony: cbch fn 110 crc 0 header 20", suffix)

    def test_loaded_cbch(self):
        self.assertEqual(gsmnet_access.request_reference(2481, 0x79), '790c2b')
        self.assertEqual(gsmnet_access.request_reference(2481 + 42432, 0x79), '790c2b')
        for tn in (1, 2, 3):
            for suffix, fn in (('000', 6), ('001', 57)):
                signal = f'telephony: cbch pch fn {fn} tn {tn}'
                self.assertEqual(gsmnet_cbch.protected_read(signal, suffix, tn), fn)
                self.assertIsNone(gsmnet_cbch.protected_read(signal, suffix, tn + 1))
                for wrong in (fn + 1, fn + 51, fn + 459 * 4):
                    self.assertIsNone(gsmnet_cbch.protected_read(
                        f'telephony: cbch pch fn {wrong} tn {tn}', suffix, tn))
        log = ("telephony: ccch page fn 2301\ntelephony: rach fn 2481 ra 81\n"
               "telephony: circuit assignment fn 2511 ref 810c2b\n"
               "Received 'RR_EST_IND' from RR (sapi 0)\nReceived 'RR_REL_IND' from RR (sapi 0)")
        check = gsmnet_cbch.accepted_access
        self.assertTrue(check(log, '000', 1, 2))
        self.assertTrue(check(log.replace('2301', '2307'), '001', 1, 2))
        self.assertIsNone(check(log, '001', 1, 2))
        self.assertIsNone(check(log, '000', 1, 1))
        self.assertIsNone(check(log, '000', 1, 3))
        self.assertIsNone(check('PACCH match=1\n' + log, '000', 1, 2))
        for field in ('ccch page', 'rach fn', '810c2b', 'RR_EST_IND', 'RR_REL_IND'):
            self.assertIsNone(check(log.replace(field, 'missing'), '000', 1, 2))

    def test_multipage_cbch(self):
        msg = gsmnet_cbch.page(0x1234, "UNSUBSCRIBED", 51, 2, 2)
        self.assertEqual(len(msg), 88)
        self.assertEqual(msg[:6], bytes.fromhex("123400330122"))
        for first in (8, 32):
            fn = 408 * 40 + first
            def line(offset, header, crc=0):
                return f"telephony: cbch fn {fn + offset} crc {crc} header {header}\n"
            start = line(0, "20")
            end = "".join(line(n * 408 + i * 51, h)
                          for n in (2, 3) for i, h in enumerate(("20", "21", "22", "33")))
            self.assertEqual(gsmnet_cbch.skipped_page(start + end, first), fn)
            for extra in (line(51, "21"), line(408, "20"), line(459, "ff", 2)):
                self.assertIsNone(gsmnet_cbch.skipped_page(start + extra + end, first))
            self.assertIsNone(gsmnet_cbch.skipped_page(start + end[:-8], first))

    def test_combined_cbch(self):
        for combined in (True, False):
            _, cfg = self.render(cbch_combined=combined)
            self.assertEqual(cfg['bsc'].count('+CBCH'), 2)
            expected = 'CCCH+SDCCH4+CBCH' if combined else 'SDCCH8+CBCH'
            self.assertEqual(cfg['bsc'].count('phys_chan_config ' + expected + '\n'), 2)

    def test_call_options(self):
        for enabled in (False, True):
            _, cfg = self.render(mncc=enabled, trace_meas=enabled)
            self.assertEqual('msc\n mncc external RUN/mncc.sock\n' in cfg['msc'], enabled)
            self.assertEqual('logging level meas debug' in cfg['bsc'], enabled)

    def test_packet_access(self):
        for two_phase in (False, True):
            for trace in (False, True):
                _, cfg = self.render(two_phase=two_phase, trace_pcu=trace)
                for cell in range(2):
                    pcu = cfg[f'pcu{cell}']
                    self.assertEqual('pcu\n two-phase-access\n' in pcu, two_phase)
                    self.assertEqual('logging level all debug' in pcu, trace)
                    self.assertIn(f'pcu-socket RUN/pcu_bts_{cell}', pcu)

    def test_variations(self):
        _, cfg = self.render(a5='1', codecs=['fr', 'efr', 'amr'], egprs=True,
                             gprs_ciphering=False, auth_required=True)
        self.assertIn('codec-list fr1 fr2 fr3', cfg['bsc'])
        self.assertIn('encryption a5 0 1', cfg['bsc'])
        self.assertIn('encryption a5 0 1', cfg['msc'])
        self.assertIn('authentication required', cfg['msc'])
        self.assertIn('gprs mode egprs', cfg['bsc'])
        self.assertIn('auth-policy accept-all', cfg['sgsn'])

    def test_other_sgsn(self):
        argv, _ = self.render(sgsn='/opt/sgsn/osmo-sgsn')
        self.assertEqual(argv['sgsn'][0], '/opt/sgsn/osmo-sgsn')

    def test_changed_template_is_an_error(self):
        saved = TEMPLATES['osmo-bsc.cfg']
        TEMPLATES['osmo-bsc.cfg'] = 'network\n@BTS@\n'
        try:
            with self.assertRaises(gsmnet.NetError):
                self.render()
        finally:
            TEMPLATES['osmo-bsc.cfg'] = saved

    def test_msisdn(self):
        self.assertEqual(gsmnet.msisdn('001010000001000'), '1000')
        self.assertEqual(gsmnet.msisdn('001010000001001'), '1001')


class StockCheck(unittest.TestCase):
    def test_submit_pdu(self):
        # The PDU the MSC accepted and delivered in the S8.1 runs.
        self.assertEqual(stock_check.submit_pdu('1001', 'FW89 S8.1').hex().upper(),
                         '1100048101100000AA09C62B2E079AE25C31')

    def test_gsm7_pack(self):
        self.assertEqual(stock_check.gsm7_pack('hellohello').hex(), 'e8329bfd4697d9ec37')


if __name__ == '__main__':
    unittest.main()
