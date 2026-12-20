# SPDX-License-Identifier: MIT
"""One local FR call at a time via OsmoMSC's MNCC v8 socket and the two MGW legs."""
import ctypes
import math
import re
import select
import socket
import struct
import threading

SETUP_REQ, SETUP_IND, SETUP_RSP, SETUP_CNF, COMPLETE_REQ, COMPLETE_IND = range(0x101, 0x107)
PROCEEDING, ALERT_REQ, ALERT_IND = 0x108, 0x10a, 0x10b
DISC_REQ, DISC_IND, REL_REQ, REL_IND, REL_CNF = range(0x10e, 0x113)
FACILITY_REQ, FACILITY_IND = 0x113, 0x114
# MNCC v8: four numbers, cause, progress, user-user after the bearer.
FACILITY = 104 + 4 * 52 + 56 + 12 + 136
START_IND, START_RSP, STOP_IND, STOP_RSP = 0x115, 0x116, 0x118, 0x119
HOLD_IND, HOLD_CNF, RETRIEVE_IND, RETRIEVE_CNF = 0x11f, 0x120, 0x122, 0x123
REJ_IND, RTP_CREATE, RTP_CONNECT = 0x128, 0x204, 0x205
# Version, sizeof(struct gsm_mncc), data frame size and field offsets are negotiated at connect.
HELLO = (0x400, 8, 1896, 8, 104, 796, 812, 832)
TONE = {ord('1'): (697, 1209), ord('2'): (697, 1336)}


class Encoder:
    """Encode one 20 ms frame of silence or DTMF into a GSM full-rate RTP payload."""
    def __init__(self):
        lib = self.lib = ctypes.CDLL('libgsm.so.1')
        lib.gsm_create.argtypes = []
        lib.gsm_create.restype = ctypes.c_void_p
        lib.gsm_destroy.argtypes = [ctypes.c_void_p]
        lib.gsm_destroy.restype = None
        lib.gsm_encode.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_short), ctypes.c_void_p]
        lib.gsm_encode.restype = None
        lib.gsm_decode.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.POINTER(ctypes.c_short)]
        lib.gsm_decode.restype = ctypes.c_int
        self.state = lib.gsm_create()
        if not self.state:
            raise MemoryError('gsm_create')
        self.decoder = lib.gsm_create()
        if not self.decoder:
            lib.gsm_destroy(self.state)
            raise MemoryError('gsm_create')
        self.offset = 0

    def decode(self, incoming):
        samples = (ctypes.c_short * 160)()
        if len(incoming) != 33 or self.lib.gsm_decode(self.decoder, incoming, samples):
            raise ValueError('invalid conference FR input')
        return samples

    def frame(self, tone, incoming=None):
        samples = self.decode(incoming) if incoming is not None else (ctypes.c_short * 160)()
        if tone:
            row, col = TONE[tone]
            for i in range(160):
                t = 2 * math.pi * (self.offset + i) / 8000
                samples[i] = samples[i] // 2 + round(6000 * (math.sin(t * row) + math.sin(t * col)))
        self.offset += 160
        data = ctypes.create_string_buffer(33)
        self.lib.gsm_encode(self.state, samples, data)
        return data.raw

    def close(self):
        self.lib.gsm_destroy(self.state)
        self.lib.gsm_destroy(self.decoder)


class Controller:
    def __init__(self):
        self.stop = threading.Event()
        self.failure = None
        self.media = {}
        self.mixers = {}
        self.other = {}
        self.remote = 0x41000000
        self.released = threading.Event()
        self.reset()

    def disconnect(self):
        for sock in self.media:
            sock.close()
        self.media.clear()
        self.other.clear()
        self.stop_mixing()

    def stop_mixing(self):
        for mixer in self.mixers.values():
            mixer.close()
        self.mixers.clear()

    def reset(self):
        self.disconnect()
        self.held = self.source = self.tone = 0
        self.frames = self.muted = self.tones = 0
        self.setup = None
        self.waiting = None
        self.answered = False

    def start(self, folder):
        self.encoder = Encoder()
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        try:
            self.sock.settimeout(5)
            self.sock.connect(str(folder / 'mncc.sock'))
            if self.sock.recv(4096) != struct.pack('=8I', *HELLO):
                raise ValueError('test requires OsmoMSC MNCC v8')
        except Exception:
            self.sock.close()
            self.encoder.close()
            raise
        self.thread = threading.Thread(target=self.run)
        self.thread.start()

    def close(self):
        self.stop.set()
        self.thread.join()
        self.sock.close()
        self.reset()
        self.encoder.close()
        if self.failure:
            raise self.failure

    def run(self):
        try:
            while not self.stop.is_set():
                readers, _, _ = select.select([self.sock, *self.media], [], [], 0.1)
                for sock in readers:
                    if sock is self.sock:
                        self.message(self.sock.recv(4096))
                    elif sock in self.media:
                        self.relay(sock)
        except Exception as error:
            self.failure = error
            print('MNCC controller failed', error, flush=True)

    def send(self, kind, ref, packet=None):
        data = bytearray(HELLO[2] if packet is None else packet)
        struct.pack_into('=II', data, 0, kind, ref)
        if kind in (SETUP_REQ, SETUP_RSP, ALERT_REQ):
            # Sending the other leg's SDP would route media around the relay.
            data[850:] = bytes(len(data) - 850)
        self.sock.sendall(data)

    def attach(self, ref, packet):
        # MNCC_RTP_CREATE carries a native sockaddr_storage after the two 32-bit words.
        family, = struct.unpack_from('=H', packet, 8)
        port, = struct.unpack_from('!H', packet, 10)
        if family != socket.AF_INET or packet[12:16] != socket.inet_aton('127.0.0.1') or not port:
            raise ValueError('expected a local IPv4 MGW')
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.connect(('127.0.0.1', port))
        self.media[sock] = ref
        data = bytearray(packet)
        struct.pack_into('!H', data, 10, sock.getsockname()[1])
        # Both the legacy address and the SDP must describe the relay endpoint.
        sdp = packet[144:].split(b'\0', 1)[0]
        if sdp:
            audio = b'm=audio %d' % sock.getsockname()[1]
            sdp = re.sub(rb'm=audio [0-9]+', audio, sdp)
            data[144:] = sdp.ljust(len(data) - 144, b'\0')
        self.send(RTP_CONNECT, ref, data)

    def relay(self, sock):
        packet = sock.recv(2048)
        if len(self.media) != 2:
            return
        if len(packet) != 45 or packet[0] != 0x80 or packet[12] >> 4 != 13:
            return
        peer = next(s for s in self.media if s is not sock)
        self.frames += 1
        if sock in self.mixers:
            mixer = self.mixers[sock]
            frame = mixer.offset // 160
            # The local third participant plays 400 ms of each tone.
            tone = ord('1') if 10 <= frame < 30 else ord('2') if 40 <= frame < 60 else 0
            packet = packet[:12] + mixer.frame(tone, packet[12:])
        elif self.held:
            packet = packet[:12] + self.encoder.frame(0)
            self.muted += 1
        elif self.tone and self.source == self.media[sock]:
            packet = packet[:12] + self.encoder.frame(self.tone)
            self.tones += 1
        peer.send(packet)

    def offer_waiting(self):
        """Offer a local signalling-only call to the already connected receiver."""
        if not self.other or self.waiting or self.setup is None:
            raise ValueError('expected just the original pair')
        data = bytearray(self.setup)
        # MNCC v8 puts calling immediately after called (four ints and char[33],
        # padded to 52 bytes). Reuse only the local receiver and bearer settings.
        calling = HELLO[4] + 52
        struct.pack_into('=4i33s', data, calling, 0, 1, 0, 0, b'1002')
        fields, = struct.unpack_from('=I', data, 8)
        struct.pack_into('=I', data, 8, fields | 0x04)  # MNCC_F_CALLING
        self.remote += 1
        self.released.clear()
        self.answered = False
        self.waiting = self.remote
        self.send(SETUP_REQ, self.waiting, data)

    def join(self, packet):
        fields, = struct.unpack_from('=I', packet, 8)
        length, = struct.unpack_from('=I', packet, FACILITY)
        invoke = packet[FACILITY + 4:FACILITY + 12]
        if (not self.answered or self.held not in self.other or len(self.media) != 2 or
                not fields & 0x200 or length != 8 or invoke[:4] != b'\xa1\x06\x02\x01' or
                invoke[5:] != b'\x02\x01\x7c'):
            raise ValueError('expected BuildMPTY on the answered waiting leg')
        for sock in self.media:
            self.mixers[sock] = Encoder()
        data = bytearray(HELLO[2])
        struct.pack_into('=I', data, 8, 0x200)
        struct.pack_into('=I5B', data, FACILITY, 5, 0xa2, 3, 2, 1, invoke[4])
        self.held = 0
        self.send(FACILITY_REQ, self.waiting, data)

    def leave_conference(self):
        if not self.waiting or len(self.mixers) != 2:
            raise ValueError('no live conference')
        data = bytearray(HELLO[2])
        struct.pack_into('=I', data, 8, 0x20)  # MNCC_F_CAUSE
        struct.pack_into('=5i', data, HELLO[4] + 4 * 52, 0, 0, 0, 0, 16)
        self.send(DISC_REQ, self.waiting, data)

    def message(self, packet):
        if len(packet) != HELLO[2]:
            raise ValueError(f'unexpected MNCC packet size {len(packet)}')
        kind, ref = struct.unpack_from('=II', packet)
        if kind == SETUP_IND:
            if packet[120:125] not in (b'1000\0', b'1001\0'):
                raise ValueError('expected paired subscriber')
            self.reset()
            self.remote += 1
            self.setup = packet
            self.other = {ref: self.remote, self.remote: ref}
            self.send(PROCEEDING, ref)
            self.send(SETUP_REQ, self.remote, packet)
            return
        if ref == self.waiting:
            if kind == SETUP_CNF:
                if self.held not in self.other:
                    raise ValueError('waiting call answered before hold')
                self.answered = True
                self.send(COMPLETE_REQ, ref)
            elif kind == FACILITY_IND:
                self.join(packet)
            elif kind == DISC_IND:
                self.send(REL_REQ, ref, packet)
            elif kind in (REL_IND, REL_CNF, REJ_IND):
                self.stop_mixing()
                self.waiting = None
                self.released.set()
            return
        if ref not in self.other:
            return
        peer = self.other[ref]
        if kind == RTP_CREATE:
            self.attach(ref, packet)
        elif kind == ALERT_IND:
            self.send(ALERT_REQ, peer, packet)
        elif kind == SETUP_CNF:
            self.send(COMPLETE_REQ, ref)
            self.send(SETUP_RSP, peer, packet)
        elif kind == HOLD_IND:
            self.held = ref
            self.send(HOLD_CNF, ref)
        elif kind == RETRIEVE_IND and self.held == ref:
            self.held = 0
            self.send(RETRIEVE_CNF, ref)
        elif kind == START_IND:
            self.tone, = struct.unpack_from('=I', packet, HELLO[5] + 4)
            if self.tone not in TONE:
                raise ValueError('unexpected keypad code')
            self.source = ref
            self.send(START_RSP, ref, packet)
        elif kind == STOP_IND and self.source == ref:
            self.source = self.tone = 0
            self.send(STOP_RSP, ref)
        elif kind == DISC_IND:
            self.send(REL_REQ, ref, packet)
            self.send(DISC_REQ, peer, packet)
            self.disconnect()
        elif kind in (REL_IND, REJ_IND):
            self.send(DISC_REQ, peer, packet)
            self.disconnect()


class AnsweringEndpoint(Controller):
    """Answer 1001 locally for the single-handset FR assignment test."""
    def __init__(self):
        super().__init__()
        self.ref = None
        self.connected = threading.Event()

    def message(self, packet):
        if len(packet) != HELLO[2]:
            raise ValueError(f'unexpected MNCC packet size {len(packet)}')
        kind, ref = struct.unpack_from('=II', packet)
        if kind == SETUP_IND:
            if self.ref is not None or packet[120:125] != b'1001\0':
                raise ValueError('expected a single call to 1001')
            self.ref = ref
            self.send(PROCEEDING, ref)
        elif ref == self.ref:
            if kind == RTP_CREATE and not self.media:
                # OsmoMSC acknowledges the assignment with the local MGW address.
                self.attach(ref, packet)
                self.send(ALERT_REQ, ref)
                self.send(SETUP_RSP, ref)
            elif kind == COMPLETE_IND and self.media:
                self.connected.set()
            elif kind == DISC_IND:
                self.send(REL_REQ, ref, packet)
            elif kind in (REL_IND, REL_CNF, REJ_IND):
                self.disconnect()
                self.released.set()
