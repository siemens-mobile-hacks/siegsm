# SieGSM

SieGSM contains the Siemens SGOLD2 GSM and SIM stack used by FW89, the
Osmocom integration, and its host and virtual-phone tests. The initial
source snapshot is from FW89 `1ce586fb`.

## Host build

Use Linux with CMake 3.20 or newer, Ninja, a C17 compiler, Git, patch,
Python 3 and the development packages used by the Osmocom host programs.
The capability test uses pycrate 0.8.1. The source fetcher checks pinned
Git revisions and the talloc archive checksum. It leaves upstream code in
`build/osmocom-src`. The build patches private copies.

```sh
python3 -m venv .venv
. .venv/bin/activate
python3 -m pip install pycrate==0.8.1
python3 tools/telephony/fetch_osmocom.py
cmake -S . -B build/host -G Ninja
cmake --build build/host
ctest --test-dir build/host --output-on-failure
```

For an existing source tree, omit the fetch and pass
`-DFW89_OSMOCOM_SRC=/absolute/path/to/build/osmocom-src` when configuring.
The host build produces `osmo_mobile`, `osmo_modem` and `osmo_virtphy`
under `build/host/third_party/osmocom`. It tests SIM protocol selection,
network tools, call control, MS capabilities and RLC/MAC. The Linux executables use a
virtual layer 1. Hardware-dependent tests run in the firmware checkout.

For just the SIM PPS library and synthetic network tests without fetching
Osmocom or installing pycrate, configure with `-DSIEGSM_OSMOCOM=OFF`.
The emulator argument tests run when the FW89 driver is present.

## Firmware interface

* `hal` supplies AFC, RF, SIM and TPU drivers. The board port supplies
  register descriptions, interrupt handling, clocks and GPIO. For restart,
  the firmware adapter also provides `hal_mutex_timedlock` (milliseconds)
  and `hal_pmic_inhibit_sim` to prevent re-enabling the rail until reset.
  Call `sim_prepare_reset` only for a terminal restart and check its return
  value before resetting. The Linux PPS library needs no hardware adapter.
* `platform/gsm-l1` schedules the DSP, handles physical channels and uses
  the board's calibration reader. `platform/sim` implements the SIM protocol.
  The firmware builds these sources into its chip port and exposes
  `platform/include`. The host and bare-metal builds keep their own adapters.
* `include/siegsm/l1.h` is the worker and radio-control interface.
  `src/l1.c` bridges layer 1 to the in-process L1CTL port. The application
  provides the two callbacks in `include/siegsm/port.h`.
* With `OSMO_PORT=nuttx`, CMake target `siegsm` links the bridge with
  layer23 and GPRS. The application provides the lifecycle hooks,
  configuration and SIM, call and registration event handling via the
  service-facing headers in `third_party/osmocom/port/nuttx/api`.
  FW89 owns transmission policy, settings, bus, UI and device identity.

## Emulator checks

FW89 pins this repository at `third_party/siegsm`. From that firmware
checkout use its configured toolchain and stock-image environment. The
firmware copies both the driver and platform trees for its NuttX build.
The following tests run on disposable emulator images. No physical radio
or physical SIM is required.

```sh
python3 tools/emu/haltest.py --board el71 --suite afc --suite rf --suite sim --suite tpu
python3 third_party/siegsm/test/emu/gsm-sync/run.py --board el71
python3 third_party/siegsm/test/emu/gsm-l1/run.py --board el71
python3 third_party/siegsm/test/emu/telephony.py --board el71
```

For runners outside the submodule layout, set `FW89_ROOT` to the configured
FW89 checkout containing the matching module revision. Board calibration
tests use that checkout's board generators and EELITE reader. The network
fixtures in `tools/telephony/hostnet` and `tools/gsmnet` need local Osmocom
programs. The emulator's firmware and reference images remain in FW89.

## Licensing

Original contributions are MIT licensed, see [LICENSE](LICENSE). The
[provenance and license inventory](third_party/osmocom/PROVENANCE) covers
the upstream code and the licenses for the resulting binaries. This
repository carries the build, port and patches. It contains no stock
firmware, subscriber data or fetched Osmocom source trees.

## Single-part text SMS

The phone port transmits through OsmocomBB's layer23 event loop. The service
centre comes from the SIM SMSP record or configured service centre. A successful
submit result means RP-ACK from the SMS centre. The receiving callback stores
the text before RP-ACK. Storage failure returns a memory-capacity error.
The application controls permission, registration, the message store and UI.

The UTF-8 codec in `include/siegsm/sms.h` packs the GSM default and extension
alphabets (160 septets) or UCS-2 big endian (70 BMP characters), one text per
TPDU. No multipart, binary, application port, alphanumeric sender or recipient
delivery reports. The independent paired test is
`test/emu/gsmnet_sms.py --no-build` in a configured FW89 checkout with the
local two-cell network tools and debug builds for EL71 and S75.

## Two phones with speech audio

Set `FW89_ROOT` to the debug FW89 checkout when running outside the submodule.
Point `PMB887X_EMU` at a launcher using the web fork's native QEMU with the
`PMB887X_MIC_FILE` model. Install the local Osmocom network programs described
in FW89's `doc/research/emulator-gsm.md`. Run alone on that network.

```sh
python3 test/emu/gsmnet_pair.py --no-build --microphones
```

Each phone calls and answers from the keypad. The test checks the handset DSP
and PMIC commands, then the far-end audio recorded while both traffic channels
are connected. Each microphone alternates 1.5 s of tone with 1.5 s of silence
(691 Hz EL71, 1237 Hz S75). For each call and receiver the upper quartile of
tone amplitude must reach eight PCM counts and exceed the lower quartile by
at least 20 dB. This measures digital audio transport only. The default runner
without `--microphones` also supports QEMU builds without microphone input.

Run `test/emu/gsmnet_services.py --no-build` for a local FR call with
OsmoMSC MNCC v8 and the host GSM FR encoder (`libgsm.so.1`, Debian
`libgsm1`, TU-Berlin-2.0). The paired test selects `--mncc` for this
network instance. The controller uses a Unix socket under `build/gsmnet`
and loopback media sockets. It mutes the stream during hold and encodes
two DTMF tones in the peer's stream between START and STOP. The test
requires the expected keypad state transitions, both acknowledgements
per digit, sustained traffic, normal clearing, zero bad FACCH blocks
and both tone pairs in the receiving handset's recording. The default
MSC handler remains available for `gsmnet_pair.py --dtmf reject`.

Use `test/emu/gsmnet_release.py --no-build` to check refusal, cancellation and
redial on the same pair. All three paired tests also accept
`--el71 /path/to/el71.bin --s75 /path/to/s75.bin` in place of `--no-build`.
Use fresh debug emulator images with empty stores for the SMS test. It writes
to the driver's disposable copies and verifies both stores after offline reboot.
