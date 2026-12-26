# SieGSM

SieGSM is a portable GSM/GPRS and SIM stack for Siemens SGOLD2 (PMB887x) phones: a layer 1 on the
phone's DSP, TPU and RF front end, the SIM protocol, and OsmocomBB's layer23 with GPRS in the same
address space. This repository also holds its host tests, its virtual-phone tests and the tools for
a local Osmocom network. The firmware [FW89](https://github.com/siemens-mobile-hacks/FW89) is its
main user.

| Document | Content |
|---|---|
| [doc/api.md](doc/api.md) | The API and the port: what a firmware provides and what it gets |
| [CHANGELOG.md](CHANGELOG.md) | API and port changes by version |
| [doc/gsm-issues.md](doc/gsm-issues.md) | Known defects, limits and stock features that are missing |
| [doc/stock-gsm.md](doc/stock-gsm.md) | GSM in the stock firmware: Ghidra references across 31 builds |
| [doc/microphone.md](doc/microphone.md) | The stock microphone paths and what a port has to do for them |
| [third_party/osmocom/PROVENANCE](third_party/osmocom/PROVENANCE) | Osmocom sources, patches and licences |

## Host build

You need Linux with CMake 3.20 or newer, Ninja, a C17 compiler, Git, patch, Python 3 and the
development packages of the Osmocom host programs. The capability test uses pycrate 0.8.1.

```sh
python3 -m venv .venv
. .venv/bin/activate
python3 -m pip install pycrate==0.8.1
python3 tools/telephony/fetch_osmocom.py
cmake -S . -B build/host -G Ninja
cmake --build build/host
ctest --test-dir build/host --output-on-failure
```

`fetch_osmocom.py` checks the pinned Git revisions and the talloc archive's checksum and leaves the
upstream code in `build/osmocom-src`; the build patches private copies. To use an existing source
tree, skip the fetch and configure with `-DFW89_OSMOCOM_SRC=/absolute/path/to/build/osmocom-src`.

The build produces `osmo_mobile`, `osmo_modem` and `osmo_virtphy` under
`build/host/third_party/osmocom`; these Linux programs use a virtual layer 1. The tests cover SIM
protocol selection, the network tools, call control, MS capabilities, RLC/MAC, and layer 1's
scheduling against fakes of the port. Tests on hardware or on calibration dumps run in the firmware
checkout.

`-DSIEGSM_OSMOCOM=OFF` builds without the Osmocom sources and pycrate: layer 1, the SIM protocol,
the host port, the SIM menu, and their tests with those of the network tools. The emulator argument
tests run when the FW89 driver is present.

`tools/check_independent.sh` checks that nothing needs a firmware or NuttX header
([api.md, section 8](doc/api.md#8-independence-check)).

## Using it in a firmware

[doc/api.md](doc/api.md) describes the interface in full. In short:

- `include/siegsm/siegsm.h` is the versioned entry point: `siegsm_init()` takes a
  `struct siegsm_config` with the application's event callbacks. It includes the public headers:
  `gsm_l1.h` and `l1.h` (layer 1 and its worker), `sim.h`, `sms.h`, `stk.h`, `cbch.h`, `ussd.h` and
  `l23/` (registration, calls, SMS, USSD, SIM, GPRS, cell information).
- `include/siegsm/port/` is what the firmware implements at link time: `os.h` (mutexes, semaphores,
  time, interrupt masking), `log.h`, `l1hw.h` (TPU, RF, AFC, DSP, calibration, board facts, sensors,
  clocks), `simhw.h` (the SIM line) and `net.h` (DNS servers). The register drivers behind them are
  the firmware's.
- With `OSMO_PORT=inproc`, the CMake target `siegsm` links the bridge with layer23 and GPRS in the
  firmware's address space. `SIEGSM_OSMO_PORT_DIR` names the firmware's Osmocom port directory
  (`config.h`, optionally `prefix.h`, `include/` and `sources.cmake`).
- Transmission policy, settings, IPC, UI, storage and the phone's identity are the firmware's.

SieGSM advertises GPRS class 1, because its scheduler runs one timeslot.

### SMS

A submit goes out through layer23's event loop, with the service centre of the SIM's SMSP record or
a configured one. Its success means RP-ACK from the service centre; whether the recipient got the
message comes in a separate status report. A received message goes to the application's callback,
which stores it before the RP-ACK is sent. Only a full store (`-ENOSPC`) is answered with "memory
capacity exceeded", which makes the network wait for `osmo_l23_sms_memory_available()`; any other failure
is a protocol error, and the network sends the message again. Permission, registration, the message store and the UI are the application's.

The codec in `include/siegsm/sms.h` packs UTF-8 into the GSM default and extension alphabets (160
septets) or UCS-2 big endian (70 BMP characters) in one TPDU. `siegsm_sms_split()` builds
concatenated TPDUs with a 16-bit reference for longer texts. The caller can assign a TP-MR and
request a status report for each part.

## Emulator tests

FW89 pins this repository at `third_party/siegsm`. Run these from that checkout, with its toolchain
and stock images configured. They work on disposable emulator images; no physical radio or SIM is
needed.

```sh
python3 tools/emu/haltest.py --board el71 --suite afc --suite rf --suite sim --suite tpu  # FW89's drivers
python3 third_party/siegsm/test/emu/gsm-sync/run.py --board el71
python3 third_party/siegsm/test/emu/gsm-l1/run.py --board el71
python3 third_party/siegsm/test/emu/telephony.py --board el71
```

Outside the submodule layout, set `FW89_ROOT` to a configured FW89 checkout with the matching SieGSM
revision. The network fixtures in `tools/telephony/hostnet` and `tools/gsmnet` need local Osmocom
programs; FW89's [test network guide][network] lists them.

### Two phones

These tests run an EL71 and an S75 on the local two-cell Osmocom network. Run them alone on that
network. Each takes `--no-build`, for existing debug builds, or
`--el71 /path/to/el71.bin --s75 /path/to/s75.bin`.

| Test | Checks |
|---|---|
| `test/emu/gsmnet_pair.py` | Each phone calls and answers from the keypad; normal clearing. `--dtmf reject` uses the MSC's default handler |
| `test/emu/gsmnet_pair.py --microphones` | The same with speech audio, below |
| `test/emu/gsmnet_services.py` | A local FR call with hold and DTMF, below; `--waiting` and `--conference` for those services |
| `test/emu/gsmnet_release.py` | Refusal, cancellation and redial |
| `test/emu/gsmnet_sms.py` | Texts both ways, and both stores after an offline reboot. It writes to the driver's disposable copies; use fresh debug images with empty stores |

**Microphones.** `PMB887X_EMU` must point at a launcher of the web fork's native QEMU, which has the
`PMB887X_MIC_FILE` model; without `--microphones` other QEMU builds work too. The test checks the
handset's DSP and PMIC commands, then the far-end audio recorded while both traffic channels are
connected. Each microphone alternates 1.5 s of tone with 1.5 s of silence (691 Hz EL71, 1237 Hz
S75). For each call and receiver the upper quartile of the tone's amplitude must reach 8 PCM counts
and be at least 20 dB above the lower quartile. This measures the digital audio transport only.
[doc/microphone.md](doc/microphone.md) compares the two emulator input models.

**Services.** `gsmnet_services.py` drives OsmoMSC through MNCC v8 and needs the GSM FR encoder
`libgsm.so.1` (Debian `libgsm1`). Its controller uses a Unix socket under `build/gsmnet` and
loopback media sockets, mutes the stream during hold and encodes two DTMF tones into the peer's
stream between START and STOP. The test requires the expected keypad state changes, both
acknowledgements per digit, sustained traffic, normal clearing, no bad FACCH block, and both tone
pairs in the receiving handset's recording.

## Licensing

SieGSM's own code is MIT licensed, see [LICENSE](LICENSE). A firmware linked with the Osmocom stack
is AGPL-3.0 as a whole; [PROVENANCE](third_party/osmocom/PROVENANCE) lists the upstream code and its
licences. The repository holds the build, the port and the patches, and no stock firmware,
subscriber data or fetched Osmocom sources.

[network]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/gsm-test-network.md#what-it-needs
