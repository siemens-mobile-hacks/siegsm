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
        self.state = lib.gsm_create()
        if not self.state:
            raise MemoryError('gsm_create')
        self.offset = 0

    def frame(self, tone):
        samples = (ctypes.c_short * 160)()
        if tone:
            row, col = TONE[tone]
            for i in range(160):
                t = 2 * math.pi * (self.offset + i) / 8000
                samples[i] = round(6000 * (math.sin(t * row) + math.sin(t * col)))
        self.offset += 160
        data = ctypes.create_string_buffer(33)
        self.lib.gsm_encode(self.state, samples, data)
        return data.raw

    def close(self):
        self.lib.gsm_destroy(self.state)


class Controller:
    def __init__(self):
        self.stop = threading.Event()
        self.failure = None
        self.media = {}
        self.other = {}
        self.remote = 0x41000000
        self.released = threading.Event()
        self.reset()

    def disconnect(self):
        for sock in self.media:
            sock.close()
        self.media.clear()
        self.other.clear()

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
        if self.held:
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
            elif kind == DISC_IND:
                self.send(REL_REQ, ref, packet)
            elif kind in (REL_IND, REL_CNF, REJ_IND):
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
