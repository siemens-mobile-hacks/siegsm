#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fetches the Osmocom upper stack at the commits S8.3 pinned (doc/spikes/S8.3-osmocom.md).

  fetch_osmocom.py [--dest build/osmocom-src]

Each repository is fetched shallowly at its pinned commit into DEST/<name>; talloc comes from its
release tarball, checked against its SHA-256. Nothing is built or run from the downloaded trees:
the build uses FW89's own CMake (third_party/osmocom/CMakeLists.txt). Existing checkouts at the
right commit are kept.
"""

import argparse
import hashlib
import io
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from siegsm_paths import ROOT  # noqa: E402

REPOS = {
	'libosmocore': ('https://gitea.osmocom.org/osmocom/libosmocore.git',
		'09d23d61c350ecfbee594e98559e3793fe0b3a0b'),
	'libosmo-gprs': ('https://gitea.osmocom.org/osmocom/libosmo-gprs.git',
		'47b03fe1aef8148ac6594eeb857601a5ca57bc61'),
	'osmocom-bb': ('https://gitea.osmocom.org/phone-side/osmocom-bb.git',
		'168b8c5fe49e84a8a8142e64519085b363b4982a'),
}
TALLOC = ('https://www.samba.org/ftp/talloc/talloc-2.5.0.tar.gz',
	'912afa237510ae542a7733998eb18a12bcda35ab6729c8e2ddb43e8d0ebab007',
	('talloc.c', 'talloc.h', 'LICENSE'))


def git(repo, *args):
	return subprocess.run(['git', '-C', str(repo), *args], check=True, capture_output=True,
		text=True).stdout.strip()


def fetch_repo(dest, name, url, commit):
	repo = dest / name
	if (repo / '.git').exists():
		try:
			if git(repo, 'rev-parse', 'HEAD') == commit:
				print(f'{name}: {commit[:10]} (kept)')
				return
		except subprocess.CalledProcessError:
			pass
	repo.mkdir(parents=True, exist_ok=True)
	if not (repo / '.git').exists():
		git(repo, 'init', '-q')
	git(repo, 'fetch', '-q', '--depth', '1', url, commit)
	git(repo, 'checkout', '-q', '--force', 'FETCH_HEAD')
	got = git(repo, 'rev-parse', 'HEAD')
	if got != commit:
		sys.exit(f'{name}: fetched {got}, expected {commit}')
	print(f'{name}: {commit[:10]}')


def fetch_talloc(dest):
	url, sha, members = TALLOC
	out = dest / 'talloc'
	stamp = out / '.sha256'
	if stamp.exists() and stamp.read_text().strip() == sha:
		print('talloc: 2.5.0 (kept)')
		return
	data = urllib.request.urlopen(url, timeout=120).read()
	got = hashlib.sha256(data).hexdigest()
	if got != sha:
		sys.exit(f'talloc: tarball SHA-256 {got}, expected {sha}')
	out.mkdir(parents=True, exist_ok=True)
	with tarfile.open(fileobj=io.BytesIO(data)) as tar:
		for m in members:
			src = tar.extractfile(f'talloc-2.5.0/{m}')
			(out / m).write_bytes(src.read())
	stamp.write_text(sha + '\n')
	print('talloc: 2.5.0')


def main():
	ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	ap.add_argument('--dest', type=Path, default=ROOT / 'build/osmocom-src')
	a = ap.parse_args()
	a.dest.mkdir(parents=True, exist_ok=True)
	for name, (url, commit) in REPOS.items():
		fetch_repo(a.dest, name, url, commit)
	fetch_talloc(a.dest)


if __name__ == '__main__':
	main()
