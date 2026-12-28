#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Osmocom GSM/GPRS network for pmb887x-emu, run from native Osmocom packages.

  gsmnet.py start [--cells N] [--bsic N] [--a5 0|1|3] [--codecs amr,efr,fr] [--egprs] [--no-gprs-ciphering]
                  [--auth-required] [--trxmux-port P] [--sgsn PATH]
  gsmnet.py stop
  gsmnet.py status
  gsmnet.py vty ELEMENT COMMAND...      (hlr, msc, bsc, sgsn, ggsn, mgw, stp, bts0, pcu0, ...)
  gsmnet.py subscriber IMSI             (create with MSISDN and Ki; done automatically on attach)

Phones join with `emu.py start ... --gsm trxmux --sim-imsi IMSI`; each phone gets its own cell.

The configuration templates and trxmux.py are read from the emulator's bts project
($PMB887X_BTS, default /workspace/pmb887x-emu/bts) at run time and are not copied into FW89: that
project has no licence. Rendered configs, databases and logs go to build/gsmnet/. The options
change the rendered copies only. See FW89's doc/gsm-test-network.md.
"""
import argparse
import errno
import fcntl
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from siegsm_paths import ROOT  # noqa: E402
RUN = ROOT / 'build' / 'gsmnet'
BTS = Path(os.environ.get('PMB887X_BTS', '/workspace/pmb887x-emu/bts'))

# Port layout of the bts project's stack.py and trxmux.py: every cell has its own ARFCN, IPA unit,
# BVCI, NSEI, TRX ports and VTY ports.
FIRST_ARFCN, ARFCN_STEP, MAX_CELLS = 512, 5, 24
TRX_BASE_PORT, TRX_PORTS = 6700, 3
FIRST_CELL_TCP_PORT, CELL_TCP_PORTS = 42380, 3
TRXMUX_PORT = 5750

MCC, MNC = '001', '01'
SIM_KI = '000102030405060708090A0B0C0D0E0F'
MSISDN_DIGITS = 9
VTY_PORTS = {'hlr': 4258, 'msc': 4254, 'bsc': 4242, 'sgsn': 4245, 'ggsn': 4260, 'mgw': 4243,
             'stp': 4239, 'cbc': 4264}
CODECS = {'fr': 'fr1', 'efr': 'fr2', 'amr': 'fr3', 'hr': 'hr1', 'amr-hr': 'hr3'}
POLL_S = 0.5
MAX_RESTARTS = 20


class NetError(Exception):
    pass


CAP_NET_ADMIN = 12


def has_file_cap(path, cap):
    """Whether the binary at path gets capability cap as permitted and effective from its file
    capabilities (setcap cap_net_admin+ep)."""
    try:
        raw = os.getxattr(path, 'security.capability')
    except OSError:
        return False
    magic, permitted = struct.unpack_from('<II', raw)
    return bool(magic & 1) and bool(permitted & (1 << cap))


def tun_error():
    """Why osmo-ggsn could not make its apn0 here, or None: it needs /dev/net/tun and
    CAP_NET_ADMIN, which the development container lacks (TUNSETIFF fails even as root). In a
    machine that allows TUN, an unprivileged user's probe still fails; osmo-ggsn is then fine
    when it has the capability itself (setcap cap_net_admin+ep)."""
    tunsetiff, iff_tun, iff_no_pi = 0x400454CA, 0x0001, 0x1000
    try:
        with open('/dev/net/tun', 'r+b', buffering=0) as tun:
            # Not persistent: the interface goes with the descriptor.
            fcntl.ioctl(tun, tunsetiff, struct.pack('16sH', b'gsmnetprobe%d', iff_tun | iff_no_pi))
    except OSError as e:
        ggsn = shutil.which('osmo-ggsn')
        if e.errno == errno.EPERM and ggsn and has_file_cap(os.path.realpath(ggsn), CAP_NET_ADMIN):
            return None
        return f'/dev/net/tun: {e.strerror}'
    return None


def cell_values(cell):
    trx_port = TRX_BASE_PORT + cell * 2 * TRX_PORTS
    tcp_port = FIRST_CELL_TCP_PORT + cell * CELL_TCP_PORTS
    return {'CELL': cell, 'ARFCN': FIRST_ARFCN + cell * ARFCN_STEP, 'UNIT_ID': 1800 + cell,
            'BVCI': 2 + cell, 'NSEI': 101 + cell, 'NSVC_PORT': 23010 + cell,
            'TRX_REMOTE_PORT': trx_port, 'TRX_LOCAL_PORT': trx_port + TRX_PORTS,
            'BTS_CTRL_PORT': tcp_port, 'BTS_VTY_PORT': tcp_port + 1, 'PCU_VTY_PORT': tcp_port + 2}


def template(name, values):
    text = (BTS / 'config' / name).read_text()
    return re.sub(r'@([A-Z_]+)@', lambda m: str(values[m.group(1)]), text)


def replace_line(text, pattern, new):
    """Replaces the one line matching PATTERN (a regex) with NEW, keeping its indentation."""
    lines = text.splitlines()
    hits = [i for i, line in enumerate(lines) if re.fullmatch(pattern, line.strip())]
    if len(hits) != 1:
        raise NetError(f'template changed: {len(hits)} lines match {pattern!r}')
    indent = lines[hits[0]][:len(lines[hits[0]]) - len(lines[hits[0]].lstrip())]
    lines[hits[0]] = indent + new
    return '\n'.join(lines) + '\n'


def render(opts, run):
    """Writes every config to RUN/cfg and returns {element: argv}."""
    cfg = run / 'cfg'
    cfg.mkdir(parents=True, exist_ok=True)
    operator = {'OPERATOR_MCC': MCC, 'OPERATOR_MNC': MNC}
    configs = {}

    blocks = ''
    for cell in range(opts['cells']):
        block = template('osmo-bsc-bts.cfg', cell_values(cell))
        if opts.get('bsic') is not None:
            block = replace_line(block, r'base_station_id_code \d+',
                                 f'base_station_id_code {opts["bsic"]}')
        if opts.get('cbch_unreserved'):
            # Keep both test IMSIs' protected paging positions distinct and
            # leave a four-block window despite the 8-MF broadcast cycle.
            block = replace_line(block, 'trx 0', 'channel-description bs-ag-blks-res 0\n'
                                 '  channel-description bs-pa-mfrms 9\n  trx 0')
        if opts.get('fixed_hr'):
            block, hits = re.subn(r'(?m)^(\s*timeslot 2\n[ \t]+phys_chan_config )DYNAMIC/OSMOCOM$',
                                  r'\g<1>TCH/H', block)
            if hits != 1:
                raise NetError('expected one dynamic timeslot 2 per cell')
        if opts.get('sdcch8'):
            # No SDCCH/4 on TN0. Every immediate assignment must use TN1.
            block = replace_line(block, r'phys_chan_config CCCH\+SDCCH4', 'phys_chan_config CCCH')
        elif opts.get('cbch_combined'):
            block = replace_line(block, r'phys_chan_config SDCCH8\+CBCH', 'phys_chan_config SDCCH8')
            block = replace_line(block, r'phys_chan_config CCCH\+SDCCH4',
                                 'phys_chan_config CCCH+SDCCH4+CBCH')
        elif opts.get('cbch_tn', 1) > 1:
            tn = opts['cbch_tn']
            block = replace_line(block, r'phys_chan_config SDCCH8\+CBCH', 'phys_chan_config SDCCH8')
            block, hits = re.subn(rf'(?m)^(\s*timeslot {tn}\n[ \t]+phys_chan_config )(DYNAMIC/OSMOCOM|PDCH)$',
                                  r'\g<1>SDCCH8+CBCH', block)
            if hits != 1:
                raise NetError(f'expected a free timeslot {tn} per cell')
        if opts['egprs']:
            block = replace_line(block, r'gprs mode gprs', 'gprs mode egprs')
        blocks += block
    bsc = template('osmo-bsc.cfg', operator | {'BTS': blocks.rstrip('\n')})
    codecs = ' '.join(CODECS[c] for c in opts['codecs'])
    bsc = replace_line(bsc, r'codec-list .*', f'codec-list {codecs}')
    a5 = ' '.join(sorted({'0', opts['a5']}))
    bsc = bsc.replace('network\n', f'network\n encryption a5 {a5}\n', 1)
    if opts.get('trace_meas'):
        bsc = ('log stderr\n logging filter all 1\n logging color 0\n'
               ' logging level meas debug\n' + bsc)
    configs['bsc'] = bsc

    msc = template('osmo-msc.cfg', operator)
    msc = replace_line(msc, r'encryption a5 \d', f'encryption a5 {a5}')
    # The local SMS tests read the MSC's per-message acknowledgement timestamps.
    if re.search(r'(?m)^\s*database delete-delivered ', msc):
        msc = replace_line(msc, r'database delete-delivered [01]', 'database delete-delivered 0')
    else:
        msc = replace_line(msc, r'smsc', 'smsc\n database delete-delivered 0')
    if opts['auth_required']:
        msc = replace_line(msc, r'authentication optional', 'authentication required')
    if opts.get('mncc'):
        # OsmoMSC reports the negotiated codecs on successful assignment at DCC INFO.
        msc = 'log stderr\n logging filter all 1\n logging level cc info\n' + msc
        msc += f'\nmsc\n mncc external {run / "mncc.sock"}\n'
    configs['msc'] = msc

    auth = (' auth-policy remote\n gsup remote-ip 127.0.0.1\n gsup remote-port 4222\n'
            ' encryption gea 0 3' if opts['gprs_ciphering'] else ' auth-policy accept-all')
    configs['sgsn'] = template('osmo-sgsn.cfg', {'AUTH': auth})
    ggsn = template('osmo-ggsn.cfg', {})
    configs['ggsn'] = replace_line(ggsn, r'gtp state-dir .*', f'gtp state-dir {run}')
    for name in ('stp', 'hlr', 'mgw', 'cbc'):
        configs[name] = template(f'osmo-{name}.cfg', {})
    for cell in range(opts['cells']):
        values = cell_values(cell)
        sock = run / f'pcu_bts_{cell}'
        bts = template('osmo-bts-trx.cfg', values)
        configs[f'bts{cell}'] = replace_line(bts, r'pcu-socket .*', f'pcu-socket {sock}')
        pcu = template('osmo-pcu.cfg', values)
        pcu = replace_line(pcu, r'pcu-socket .*', f'pcu-socket {sock}')
        if opts.get('two_phase'):
            pcu = replace_line(pcu, r'pcu', 'pcu\n two-phase-access')
        if opts.get('trace_pcu'):
            pcu = ('log stderr\n logging filter all 1\n logging color 0\n'
                   ' logging level all debug\n' + pcu)
        configs[f'pcu{cell}'] = pcu

    programs = {'stp': 'osmo-stp', 'hlr': 'osmo-hlr', 'mgw': 'osmo-mgw', 'msc': 'osmo-msc',
                'cbc': 'osmo-cbc', 'bsc': 'osmo-bsc', 'sgsn': 'osmo-sgsn', 'ggsn': 'osmo-ggsn'}
    argv = {}
    for name, text in configs.items():
        path = cfg / f'{name}.cfg'
        path.write_text(text)
        program = programs.get(name) or ('osmo-bts-trx' if name.startswith('bts') else 'osmo-pcu')
        argv[name] = [program, '-c', str(path)]
    argv['hlr'] += ['-l', str(run / 'hlr.db')]
    if opts.get('sgsn'):
        argv['sgsn'][0] = opts['sgsn']
    argv['trxmux'] = [sys.executable, str(BTS / 'trxmux' / 'trxmux.py'), '--cells',
                      str(opts['cells']), '--client-address', '127.0.0.1',
                      '--client-port', str(opts['trxmux_port'])]
    return argv


ORDER = ['stp', 'hlr', 'mgw', 'msc', 'cbc', 'bsc', 'sgsn', 'ggsn', 'trxmux']


def element_order(argv):
    cells = sorted((n for n in argv if n.startswith(('bts', 'pcu'))), key=lambda n: (n[3:], n))
    return [n for n in ORDER if n in argv] + cells


# --- VTY and provisioning -----------------------------------------------------------------------

def vty(element, command, timeout=10):
    """The answer to COMMAND, or to the last one of several lines."""
    port = VTY_PORTS.get(element)
    if port is None:
        m = re.fullmatch(r'(bts|pcu)(\d+)', element)
        if not m:
            raise NetError(f'unknown element {element!r}')
        values = cell_values(int(m.group(2)))
        port = values['BTS_VTY_PORT' if m.group(1) == 'bts' else 'PCU_VTY_PORT']

    def prompt(sock):
        out = b''
        while not out.rstrip().endswith((b'>', b'#')):
            chunk = sock.recv(65536)
            if not chunk:
                raise OSError('VTY closed the connection')
            out += chunk
        return out

    with socket.create_connection(('127.0.0.1', port), timeout=timeout) as sock:
        prompt(sock)
        sock.sendall(b'enable\r\n')
        prompt(sock)
        for line in command.splitlines():
            sock.sendall(line.encode() + b'\r\n')
            answer = prompt(sock)
        lines = answer.decode(errors='replace').replace('\r', '').splitlines()
    return '\n'.join(lines[1:-1])


def msisdn(imsi):
    return str(int(imsi[-MSISDN_DIGITS:]))


def provision(imsi):
    """Gives IMSI the virtual SIM's Ki (XOR-3G, for GSM and GPRS authentication) and an MSISDN
    from its last digits: 001010000001000 becomes 1000."""
    if 'No subscriber' in vty('hlr', f'show subscriber imsi {imsi}'):
        hlr_command(f'subscriber imsi {imsi} create')
    hlr_command(f'subscriber imsi {imsi} update aud3g xor-3g k {SIM_KI}')
    hlr_command(f'subscriber imsi {imsi} update msisdn {msisdn(imsi)}')


def hlr_command(command):
    out = vty('hlr', command)
    m = re.search(r'^% (?!Created|Updated|Deleted).*', out, re.M)
    if m:
        raise NetError(f'HLR: {command}: {m.group(0)}')


def provision_loop(run):
    done = set()
    while True:
        try:
            for line in vty('hlr', 'show subscribers all').splitlines():
                m = re.match(r'^\s*\d+\s+\S+\s+(\d{6,15})\s', line)
                if m and m.group(1) not in done:
                    provision(m.group(1))
                    done.add(m.group(1))
                    print(f'provisioned {m.group(1)} as {msisdn(m.group(1))}', flush=True)
        except (OSError, NetError) as e:
            print(f'provisioning: {e}', flush=True)
        time.sleep(POLL_S)


# --- supervisor ----------------------------------------------------------------------------------

def supervise(run):
    """Starts every element, restarts the ones that exit, and stops them all on SIGTERM."""
    state = json.loads((run / 'state.json').read_text())
    argv = state['argv']
    logs = run / 'logs'
    logs.mkdir(exist_ok=True)
    procs = {}

    def launch(name):
        log = open(logs / f'{name}.log', 'a')
        procs[name] = subprocess.Popen(argv[name], stdout=log, stderr=subprocess.STDOUT,
                                       stdin=subprocess.DEVNULL, cwd=run)

    def shutdown(*_):
        for p in procs.values():
            p.terminate()
        for p in procs.values():
            try:
                p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                p.kill()
        sys.exit(0)

    signal.signal(signal.SIGTERM, shutdown)
    signal.signal(signal.SIGINT, shutdown)
    for name in element_order(argv):
        if name in state['skip']:
            continue
        launch(name)
        time.sleep(0.3)
    procs['provision'] = subprocess.Popen(
        [sys.executable, str(Path(__file__).resolve()), '_provision'],
        stdout=open(logs / 'provision.log', 'a'), stderr=subprocess.STDOUT, cwd=run)
    restarts = {}
    while True:
        time.sleep(1)
        for name, p in list(procs.items()):
            if p.poll() is None or name == 'provision':
                continue
            restarts[name] = restarts.get(name, 0) + 1
            give_up = restarts[name] > MAX_RESTARTS
            with open(logs / 'supervisor.log', 'a') as f:
                f.write(f'{time.strftime("%H:%M:%S")} {name} exited with {p.returncode}, '
                        + ('giving up\n' if give_up else f'restart {restarts[name]}\n'))
            if give_up:
                del procs[name]
            else:
                launch(name)


def read_pid():
    try:
        return int((RUN / 'supervisor.pid').read_text())
    except (FileNotFoundError, ValueError):
        return None


def alive(pid):
    # A stale pid file can name another job after PID reuse. Check the
    # supervisor and the run directory before reporting or stopping it.
    if pid <= 1:
        return False
    proc = Path('/proc') / str(pid)
    try:
        if sys.platform.startswith('linux'):
            argv = (proc / 'cmdline').read_bytes().rstrip(b'\0').split(b'\0')
            return (len(argv) == 3 and Path(os.fsdecode(argv[1])).name == 'gsmnet.py'
                    and argv[2] == b'_supervise' and (proc / 'fd/1').samefile(RUN / 'supervisor.out'))
        os.kill(pid, 0)
    except (FileNotFoundError, PermissionError, ProcessLookupError):
        return False
    return True


FIXED_PORTS = [('tcp', 3002, 'BSC OML'), ('tcp', 3003, 'BSC RSL'), ('tcp', 4222, 'HLR GSUP'),
               ('tcp', 2775, 'MSC SMPP'), ('udp', 2427, 'MGW MGCP'), ('udp', 23001, 'SGSN NS')]


def busy_ports(opts):
    """Ports of the fixed Osmocom layout that something else already uses: only one such network
    can run on a machine (or container)."""
    ports = FIXED_PORTS + [('tcp', p, f'{n} VTY') for n, p in VTY_PORTS.items()]
    ports.append(('udp', opts['trxmux_port'], 'trxmux'))
    busy = []
    for proto, port, what in ports:
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM if proto == 'tcp' else socket.SOCK_DGRAM)
        # As the Osmocom programs do, so that connections in TIME_WAIT don't count.
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            s.bind(('0.0.0.0', port))
        except OSError:
            busy.append(f'{proto} {port} ({what})')
        finally:
            s.close()
    return busy


def start(opts):
    pid = read_pid()
    if pid and alive(pid):
        raise NetError(f'already running (supervisor pid {pid}); stop it first')
    # HLR and BSC can both answer VTY requests after the MSC has exited.
    # Check its M3UA transport before removing logs or launching services.
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM, socket.IPPROTO_SCTP) as probe:
            probe.bind(('127.0.0.1', 0))
            probe.listen(1)
    except OSError as e:
        raise NetError(f'OsmoMSC requires SCTP (CONFIG_IP_SCTP): {e}') from e
    busy = busy_ports(opts)
    if busy:
        raise NetError('ports in use, probably by another Osmocom network on this machine: '
                       + ', '.join(busy))
    missing = [p for p in ('osmo-bsc', 'osmo-bts-trx', 'osmo-msc', 'osmo-hlr', 'osmo-sgsn',
                           'osmo-pcu', 'osmo-mgw', 'osmo-stp') if not shutil.which(p)]
    if missing:
        raise NetError(f'not installed: {" ".join(missing)} (see doc/gsm-test-network.md)')
    if not (BTS / 'config' / 'osmo-bsc.cfg').exists():
        raise NetError(f'no bts project at {BTS}; set PMB887X_BTS')
    if not 1 <= opts['cells'] <= MAX_CELLS:
        raise NetError(f'--cells must be 1..{MAX_CELLS}')
    shutil.rmtree(RUN, ignore_errors=True)
    RUN.mkdir(parents=True)
    argv = render(opts, RUN)
    skip = []
    if (why := tun_error()):
        skip.append('ggsn')
        print(f'gsmnet: no TUN ({why}; the container needs --cap-add NET_ADMIN --device '
              '/dev/net/tun): osmo-ggsn is not started, so PDP contexts are rejected '
              '(GPRS attach still works)')
    (RUN / 'state.json').write_text(json.dumps({'opts': opts, 'argv': argv, 'skip': skip},
                                               indent=1))
    p = subprocess.Popen([sys.executable, str(Path(__file__).resolve()), '_supervise'],
                         stdout=open(RUN / 'supervisor.out', 'w'), stderr=subprocess.STDOUT,
                         stdin=subprocess.DEVNULL, start_new_session=True)
    (RUN / 'supervisor.pid').write_text(str(p.pid))
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        try:
            vty('hlr', 'show subscribers all')
            vty('bsc', 'show bts 0')
            break
        except (OSError, NetError):
            time.sleep(0.5)
    else:
        raise NetError(f'the network did not come up: see {RUN}/logs')
    print(f'gsmnet: started {opts["cells"]} cell(s), trxmux on 127.0.0.1:{opts["trxmux_port"]}; '
          f'logs in {RUN.relative_to(ROOT)}/logs')


def stop():
    pid = read_pid()
    if pid is None or not alive(pid):
        print('gsmnet: not running')
        return
    os.kill(pid, signal.SIGTERM)
    for _ in range(100):
        if not alive(pid):
            break
        time.sleep(0.1)
    else:
        os.killpg(pid, signal.SIGKILL)
    try:
        os.waitpid(pid, os.WNOHANG)
    except ChildProcessError:
        pass
    print('gsmnet: stopped')


def status():
    pid = read_pid()
    if pid is None or not alive(pid):
        print('gsmnet: not running')
        return 1
    state = json.loads((RUN / 'state.json').read_text())
    print(f'gsmnet: supervisor pid {pid}, options {state["opts"]}')
    try:
        print(vty('bsc', 'show bts 0').split('\n', 1)[0])
        print(vty('hlr', 'show subscribers all'))
    except (OSError, NetError) as e:
        print(f'gsmnet: VTY: {e}')
    sup = RUN / 'logs' / 'supervisor.log'
    if sup.exists():
        print(sup.read_text().strip())
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('start')
    p.add_argument('--cells', type=int, default=2, help='one cell per phone (default 2)')
    p.add_argument('--bsic', type=int, choices=range(64), metavar='N',
                   help='base station identity code for each cell (0..63, default from template)')
    p.add_argument('--a5', choices=('0', '1', '3'), default='0',
                   help='strongest A5 cipher allowed on the air (default 0: none)')
    p.add_argument('--codecs', default='fr',
                   help='speech codecs in preference order (the BSC takes the first one the call '
                        'allows), from fr,efr,amr,hr,amr-hr')
    p.add_argument('--fixed-hr', action='store_true', help='reserve timeslot 2 for TCH/H')
    p.add_argument('--cbch-unreserved', action='store_true',
                   help='no AGCH reservation and a nine-multiframe paging period')
    cbch = p.add_mutually_exclusive_group()
    cbch.add_argument('--sdcch8', action='store_true',
                      help='keep only CCCH on TN0, forcing all SDCCH assignments onto TN1')
    cbch.add_argument('--cbch-tn', type=int, choices=range(1, 4), default=1,
                      help='SDCCH/8 timeslot carrying CBCH')
    cbch.add_argument('--cbch-combined', action='store_true',
                   help='place CBCH on the combined CCCH/SDCCH4 timeslot')
    p.add_argument('--mncc', action='store_true',
                   help='use an external call controller on the local test socket')
    p.add_argument('--two-phase', action='store_true',
                   help='grant a single block for a Packet Resource Request on each PCU')
    p.add_argument('--trace-meas', action='store_true',
                   help='log decoded radio measurements in the BSC')
    p.add_argument('--trace-pcu', action='store_true',
                   help='include packet allocation decisions in the PCU debug logs')
    p.add_argument('--egprs', action='store_true', help='EDGE cell (BSC gprs mode egprs)')
    p.add_argument('--no-gprs-ciphering', action='store_true',
                   help='SGSN accepts everyone without authentication and GEA')
    p.add_argument('--auth-required', action='store_true', help='MSC requires authentication')
    p.add_argument('--trxmux-port', type=int, default=TRXMUX_PORT)
    p.add_argument('--sgsn', metavar='PATH',
                   help='osmo-sgsn binary to run instead of the installed one')
    sub.add_parser('stop')
    sub.add_parser('status')
    p = sub.add_parser('vty')
    p.add_argument('element')
    p.add_argument('command', nargs=argparse.REMAINDER)
    p = sub.add_parser('subscriber')
    p.add_argument('imsi')
    sub.add_parser('_supervise')
    sub.add_parser('_provision')
    a = ap.parse_args()
    try:
        if a.cmd == 'start':
            codecs = [c for c in a.codecs.split(',') if c]
            bad = [c for c in codecs if c not in CODECS]
            if bad or not codecs:
                raise NetError(f'bad --codecs {a.codecs!r}: choose from {",".join(CODECS)}')
            start({'cells': a.cells, 'bsic': a.bsic, 'a5': a.a5, 'codecs': codecs, 'egprs': a.egprs,
                   'fixed_hr': a.fixed_hr, 'sdcch8': a.sdcch8, 'cbch_unreserved': a.cbch_unreserved,
                   'cbch_combined': a.cbch_combined, 'cbch_tn': a.cbch_tn, 'mncc': a.mncc, 'trace_meas': a.trace_meas,
                   'two_phase': a.two_phase, 'trace_pcu': a.trace_pcu,
                   'gprs_ciphering': not a.no_gprs_ciphering,
                   'auth_required': a.auth_required or a.a5 != '0',
                   'trxmux_port': a.trxmux_port,
                   'sgsn': a.sgsn and str(Path(a.sgsn).resolve())})
        elif a.cmd == 'stop':
            stop()
        elif a.cmd == 'status':
            return status()
        elif a.cmd == 'vty':
            print(vty(a.element, ' '.join(a.command)))
        elif a.cmd == 'subscriber':
            provision(a.imsi)
            print(f'{a.imsi}: MSISDN {msisdn(a.imsi)}, Ki {SIM_KI} (XOR-3G)')
        elif a.cmd == '_supervise':
            supervise(RUN)
        elif a.cmd == '_provision':
            provision_loop(RUN)
    except (NetError, OSError) as e:
        print(f'gsmnet: {e}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
