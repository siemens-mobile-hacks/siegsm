# SPDX-License-Identifier: MIT
"""hostnet.py stop: only the programs it started."""
import contextlib
import io
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / 'tools/telephony/hostnet'))
import hostnet  # noqa: E402


@unittest.skipUnless(sys.platform.startswith('linux'), 'requires procfs')
class Stop(unittest.TestCase):
	def test_reused_pid(self):
		sleep = [sys.executable, '-c', 'import time; time.sleep(60)']
		with tempfile.TemporaryDirectory() as temp, patch.object(hostnet, 'RUN', Path(temp)):
			other = subprocess.Popen(sleep)
			self.addCleanup(other.wait)
			self.addCleanup(other.kill)
			with contextlib.redirect_stdout(io.StringIO()) as out:
				own = hostnet.spawn('osmo-hlr', [*sleep, f'{temp}/cfg/osmo-hlr.cfg'], cwd=temp)
				self.addCleanup(own.wait)
				self.addCleanup(own.kill)
				with open(hostnet.RUN / 'pids', 'a') as f:
					f.write(f'{other.pid} osmo-bsc\n')
				hostnet.cmd_stop(None)
			self.assertEqual(own.wait(10), -15)
			self.assertIsNone(other.poll())
			self.assertEqual(out.getvalue(), 'osmo-bsc was not running\nstopped osmo-hlr\n')
			self.assertEqual((hostnet.RUN / 'pids').read_text(), '')


if __name__ == '__main__':
	unittest.main()
