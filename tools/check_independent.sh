#!/bin/sh
# SPDX-License-Identifier: MIT
# SieGSM's independence check (doc/api.md, section 8): no firmware or NuttX include or macro in
# the portable sources, and the standalone build with its tests passes with a poisoned include
# path, where nuttx/, hal/, platform/, board.h and eelite.h all fail to compile.
#
# Usage: tools/check_independent.sh [build-dir]  (default build/independent)
# FW89_OSMOCOM_SRC: the fetched Osmocom sources (default build/osmocom-src); without them only
# the Osmocom-free part is built. PYTHON: an interpreter with pycrate for the Osmocom tests.
set -eu
cd "$(dirname "$0")/.."
build=${1:-build/independent}

# test/emu is built by a firmware checkout (doc/api.md Q5), doc/ names FW89 as an example.
dirs='include src platform port third_party/osmocom test/host CMakeLists.txt'
pattern='#[[:space:]]*include[[:space:]]*[<"](nuttx/|hal/|platform/|arch/|board\.h|eelite\.h|fw89)'
pattern="$pattern|__NuttX__|\\bCONFIG_[A-Z0-9_]+\\b|\\bFW89_(DEBUG|RAMBOOT)\\b"
# libosmocore's own CONFIG_NODE (VTY) is not NuttX's.
hits=$(git grep -n -E "$pattern" -- $dirs | grep -v 'CONFIG_NODE' || true)
if [ -n "$hits" ]; then
	echo "check_independent: firmware or NuttX references:" >&2
	echo "$hits" >&2
	exit 1
fi

poison="$build/poison"
mkdir -p "$poison/nuttx" "$poison/hal" "$poison/platform" "$poison/arch"
for h in board.h eelite.h pmb887x.h nuttx/config.h hal/os.h hal/tpu.h hal/rf.h hal/afc.h \
	hal/sim.h hal/dsp.h platform/dsp.h platform/power.h platform/cpu.h platform/board.h; do
	printf '#error "SieGSM includes the firmware header %s"\n' "$h" > "$poison/$h"
done
poison=$(cd "$poison" && pwd)

set -- -DCMAKE_C_FLAGS="-I$poison" -DCMAKE_CXX_FLAGS="-I$poison"
if [ -n "${FW89_OSMOCOM_SRC:-}" ]; then
	set -- "$@" -DFW89_OSMOCOM_SRC="$FW89_OSMOCOM_SRC"
fi
if [ -n "${PYTHON:-}" ]; then
	set -- "$@" -DPython3_EXECUTABLE="$PYTHON"
fi
export CPATH="$poison${CPATH:+:$CPATH}"
cmake -S . -B "$build" "$@" >/dev/null
cmake --build "$build" --parallel
ctest --test-dir "$build" --output-on-failure
echo "check_independent: ok"
