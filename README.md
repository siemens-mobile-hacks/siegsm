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
network tools, call control, MS capabilities, RLC/MAC and layer 1's scheduling against fakes
of the port. The Linux executables use a virtual layer 1. Tests against real hardware or
calibration dumps run in the firmware checkout.

For just the SIM PPS library and synthetic network tests without fetching
Osmocom or installing pycrate, configure with `-DSIEGSM_OSMOCOM=OFF`.
The emulator argument tests run when the FW89 driver is present.

## Firmware interface

[doc/api.md](doc/api.md) describes the API and the port; [CHANGELOG.md](CHANGELOG.md) its
versions. In short:

* `include/siegsm/siegsm.h` is the versioned entry point: `siegsm_init()` takes a
  `struct siegsm_config` with the application's event callbacks. It includes the public
  headers: `gsm_l1.h` and `l1.h` (layer 1 and its worker), `sim.h`, `sms.h`, `stk.h`,
  `cbch.h`, `ussd.h` and `l23/` (registration, calls, SMS, USSD, SIM, GPRS, cell info).
* `include/siegsm/port/` is what the firmware implements at link time: `os.h` (mutexes,
  semaphores, time, interrupt masking), `log.h`, `l1hw.h` (TPU, RF, AFC, DSP, calibration,
  board facts, sensors, clocks), `simhw.h` (the SIM line) and `net.h` (DNS servers). The
  register drivers behind them are the firmware's. Layer 1 (`platform/gsm-l1`) and the SIM
  protocol (`platform/sim`) reach the hardware only through these headers.
* With `OSMO_PORT=inproc`, CMake target `siegsm` links the bridge with layer23 and GPRS in
  the firmware's address space. `SIEGSM_OSMO_PORT_DIR` names the firmware's Osmocom port
  directory (`config.h`, optional `prefix.h`, `include/` and `sources.cmake`).
* `tools/check_independent.sh` checks that no firmware or NuttX header is needed.
  FW89 owns transmission policy, settings, bus, UI and device identity.

## Emulator checks

FW89 pins this repository at `third_party/siegsm`. From that firmware
checkout use its configured toolchain and stock-image environment. The
firmware copies the layer 1, SIM and include trees for its NuttX build.
The following tests run on disposable emulator images. No physical radio
or physical SIM is required.

```sh
python3 tools/emu/haltest.py --board el71 --suite afc --suite rf --suite sim --suite tpu  # FW89's drivers
python3 third_party/siegsm/test/emu/gsm-sync/run.py --board el71
python3 third_party/siegsm/test/emu/gsm-l1/run.py --board el71
python3 third_party/siegsm/test/emu/telephony.py --board el71
```

For runners outside the submodule layout, set `FW89_ROOT` to the configured
FW89 checkout containing the matching module revision. Board calibration
tests use that checkout's board generators and EELITE reader. The network
fixtures in `tools/telephony/hostnet` and `tools/gsmnet` need local Osmocom
programs. The emulator's firmware and reference images remain in FW89.

## Stock GSM reference

[Stock GSM on SGOLD and SGOLD2](doc/stock-gsm.md) maps the radio, SIM and
network services to Ghidra references across 31 firmware builds. In the
virtual-cell tests, EL71 v45, E71 v45 and S75 v47 advertised GPRS and EGPRS
class 10. S68 v52, C65 v56 and ME75 advertised GPRS class 10 and omitted EGPRS.
SieGSM currently advertises GPRS class 1 for its single-slot scheduler.
Use the stock survey and the [port contract](doc/api.md#44-includesiegsmportl1hwh)
when bringing up a new board or comparing a network trace.
[GSM issues and stock compatibility](doc/gsm-issues.md) records current defects,
the evidence for each, and the stock features still outside the port.

## Licensing

Original contributions are MIT licensed, see [LICENSE](LICENSE). The
[provenance and license inventory](third_party/osmocom/PROVENANCE) covers
the upstream code and the licenses for the resulting binaries. This
repository carries the build, port and patches. It contains no stock
firmware, subscriber data or fetched Osmocom source trees.

## Text SMS

The phone port transmits through OsmocomBB's layer23 event loop. The service
centre comes from the SIM SMSP record or configured service centre. A successful
submit result means RP-ACK from the SMS centre. The receiving callback stores
the text before RP-ACK. Storage failure returns a memory-capacity error.
The application controls permission, registration, the message store and UI.

The UTF-8 codec in `include/siegsm/sms.h` packs the GSM default and extension
alphabets (160 septets) or UCS-2 big endian (70 BMP characters) into one TPDU.
`siegsm_sms_split()` uses a 16-bit reference to build concatenated TPDUs for
longer texts. The caller can assign a TP-MR and request a status report on each
part. An RP-ACK confirms acceptance by the service centre. Recipient delivery
status comes from a separate TPDU. The independent paired SMS test is
`test/emu/gsmnet_sms.py --no-build` in a configured FW89 checkout with the
local two-cell network tools and debug builds for EL71 and S75.

## Two phones with speech audio

[Microphone routing](doc/microphone.md) covers stock handset, headset and recording
paths, the host port's duties, and the difference between the two emulator input models.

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
