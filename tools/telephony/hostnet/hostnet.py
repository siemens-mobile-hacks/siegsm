#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""An Osmocom GSM/GPRS network on the host, for FW89's telephony upper stack.

  hostnet.py build                 build the host programs (osmo_mobile, osmo_modem, osmo_virtphy)
  hostnet.py start [--dev IF]      start the network and add the test subscribers
  hostnet.py ms mobile|modem       start a virtual layer 1 and the layer23 app against it
  hostnet.py vty PORT CMD...       run VTY commands (enable mode) and print the answer
  hostnet.py stop                  stop everything this tool started

The network elements are Osmocom's packages (osmo-stp, -hlr, -mgw, -msc, -bsc, -bts-virtual,
-pcu, -sgsn; the osmocom-latest apt repository) and run unchanged. The phones are FW89's own
build of layer23 (third_party/osmocom, OSMO_PORT=linux). Everything listens on 127.0.89.1; the
virtual air interface is UDP multicast on IF (default: the first multicast interface that is up,
since lo usually has no MULTICAST flag). State and logs go to build/osmocom-net/.

Subscribers (COMP128v1, Ki 000102...0f; the same test SIM data as cfg/mobile.cfg, modem.cfg):
  001010000000089  MSISDN 8989  mobile
  001010000000090  MSISDN 8990  modem
VTY ports: bts 4241, bsc 4242, sgsn 4245, mobile 4247, modem 4248, msc 4254, hlr 4258.
There is no GGSN: the modem attaches to GPRS, its PDP context request goes unanswered.
"""

import argparse
import os
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tools'))
from siegsm_paths import ROOT, SIEGSM  # noqa: E402
CFG = Path(__file__).resolve().parent / 'cfg'
RUN = ROOT / 'build' / 'osmocom-net'
HOST = ROOT / 'build' / 'osmocom-host'
IP = '127.0.89.1'
ELEMENTS = ('stp', 'hlr', 'mgw', 'msc', 'bsc', 'bts-virtual', 'pcu', 'sgsn')
MCAST = ('239.193.89.1', '239.193.89.2', '5729')
SUBSCRIBERS = (('001010000000089', '8989'), ('001010000000090', '8990'))
KI = '000102030405060708090a0b0c0d0e0f'
VTY_PORTS = {'hlr': 4258, 'pcu': 4240, 'mobile': 4247, 'modem': 4248}


def vty(port, *cmds, wait=0.4):
	s = socket.create_connection((IP, port), timeout=5)
	out = b''

	def drain():
		nonlocal out
		end = time.time() + wait
		s.settimeout(0.1)
		while time.time() < end:
			try:
				d = s.recv(65536)
				if not d:
					return
				out += d
			except socket.timeout:
				pass

	drain()
	for c in ('enable', *cmds):
		s.sendall(c.encode() + b'\r\n')
		drain()
	s.close()
	return out.decode(errors='replace')


def wait_port(port, seconds=10):
	end = time.time() + seconds
	while time.time() < end:
		try:
			socket.create_connection((IP, port), timeout=1).close()
			return True
		except OSError:
			time.sleep(0.2)
	return False


def multicast_dev():
	for d in sorted(Path('/sys/class/net').iterdir()):
		flags = int((d / 'flags').read_text(), 16)
		if flags & 0x1000 and flags & 0x1 and d.name != 'lo':
			return d.name
	sys.exit('hostnet: no interface with MULTICAST is up; pass --dev')


def render(name, dev=''):
	text = (CFG / name).read_text().replace('@RUN@', str(RUN)).replace('@DEV@', dev)
	out = RUN / 'cfg' / name
	out.parent.mkdir(parents=True, exist_ok=True)
	out.write_text(text)
	return out


def spawn(name, argv, cwd=RUN, env=None):
	log = open(RUN / f'{name}.log', 'w')
	p = subprocess.Popen(argv, cwd=cwd, stdout=log, stderr=subprocess.STDOUT, env=env,
		start_new_session=True)
	with open(RUN / 'pids', 'a') as f:
		f.write(f'{p.pid} {name}\n')
	return p


def cmd_build(args):
	subprocess.run(['cmake', '-S', str(SIEGSM / 'third_party' / 'osmocom'), '-B', str(HOST),
		'-G', 'Ninja', '-DOSMO_PORT=linux', f'-DFW89_OSMOCOM_SRC={ROOT / "build/osmocom-src"}', '-DCMAKE_BUILD_TYPE=RelWithDebInfo'], check=True)
	subprocess.run(['cmake', '--build', str(HOST)], check=True)


def cmd_start(args):
	if (RUN / 'pids').exists() and (RUN / 'pids').read_text().strip():
		sys.exit('hostnet: already started (hostnet.py stop first)')
	RUN.mkdir(parents=True, exist_ok=True)
	dev = args.dev or multicast_dev()
	(RUN / 'dev').write_text(dev)
	for e in ELEMENTS:
		argv = [f'osmo-{e}', '-c', str(render(f'osmo-{e}.cfg', dev))]
		if e == 'hlr':
			argv += ['-l', str(RUN / 'hlr.db')]
		spawn(f'osmo-{e}', argv)
		time.sleep(1)
		if e == 'hlr':
			if not wait_port(VTY_PORTS['hlr']):
				sys.exit('hostnet: osmo-hlr did not start, see build/osmocom-net/osmo-hlr.log')
			for imsi, msisdn in SUBSCRIBERS:
				vty(VTY_PORTS['hlr'], f'subscriber imsi {imsi} create',
					f'subscriber imsi {imsi} update msisdn {msisdn}',
					f'subscriber imsi {imsi} update aud2g comp128v1 ki {KI}',
					f'subscriber imsi {imsi} update network-access-mode cs+ps')
	print(f'hostnet: network up on {IP}, air interface on {dev}; logs in {RUN}')


def cmd_ms(args):
	app = args.app
	l2 = RUN / f'l2-{app}'
	l2.unlink(missing_ok=True)
	dev = (RUN / 'dev').read_text().strip()
	spawn(f'virtphy-{app}', [str(HOST / 'osmo_virtphy'), '-s', str(l2), '-z', MCAST[0],
		'-y', MCAST[1], '-x', MCAST[2], '-D', dev])
	time.sleep(1)
	home = RUN / app
	home.mkdir(exist_ok=True)
	env = dict(os.environ, HOME=str(home))
	spawn(app, [str(HOST / f'osmo_{app}'), '-c', str(render(f'{app}.cfg'))], cwd=home, env=env)
	print(f'hostnet: {app} started; log build/osmocom-net/{app}.log, VTY {IP} {VTY_PORTS[app]}')


def cmd_vty(args):
	sys.stdout.write(vty(args.port, *args.cmd))


def ours(pid):
	"""Whether PID is still a program spawn() started: each has a path under RUN in its arguments.
	The numbers are reused, after a restart of the container above all."""
	try:
		# Empty for a moment after the start, longer on a busy host, and for good in a zombie.
		for _ in range(1000):
			args = Path(f'/proc/{pid}/cmdline').read_bytes()
			if args or Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()[0] == 'Z':
				break
			time.sleep(0.01)
		return os.fsencode(RUN) + b'/' in args
	except (FileNotFoundError, ProcessLookupError):
		return False


def cmd_stop(args):
	pids = RUN / 'pids'
	if not pids.exists():
		return
	for line in reversed(pids.read_text().splitlines()):
		pid, name = line.split(maxsplit=1)
		if not ours(pid):
			print(f'{name} was not running')
			continue
		try:
			os.kill(int(pid), signal.SIGTERM)
			print(f'stopped {name}')
		except ProcessLookupError:
			pass
	pids.write_text('')


def main():
	ap = argparse.ArgumentParser(description=__doc__,
		formatter_class=argparse.RawDescriptionHelpFormatter)
	sub = ap.add_subparsers(dest='cmd', required=True)
	sub.add_parser('build').set_defaults(fn=cmd_build)
	p = sub.add_parser('start')
	p.add_argument('--dev', help='network interface for the multicast air interface')
	p.set_defaults(fn=cmd_start)
	p = sub.add_parser('ms')
	p.add_argument('app', choices=('mobile', 'modem'))
	p.set_defaults(fn=cmd_ms)
	p = sub.add_parser('vty')
	p.add_argument('port', type=int)
	p.add_argument('cmd', nargs='+')
	p.set_defaults(fn=cmd_vty)
	sub.add_parser('stop').set_defaults(fn=cmd_stop)
	args = ap.parse_args()
	args.fn(args)


if __name__ == '__main__':
	main()
