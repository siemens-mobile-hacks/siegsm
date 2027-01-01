# SieGSM API and port layer

SieGSM is a GSM/GPRS stack for Siemens SGOLD2 (PMB887x) phones: a layer 1 on the phone's DSP,
TPU and RF front end, a SIM protocol driver, and OsmocomBB's layer23 (mobile app with the modem
app's GPRS stack) running in the same address space. This document defines what a firmware has
to provide to run SieGSM and what SieGSM offers in return. FW89 is one such firmware; nothing in
SieGSM depends on it.

API version: **1.0** (`SIEGSM_API_VERSION` in `include/siegsm/siegsm.h`). Changes are listed in
[CHANGELOG.md](../CHANGELOG.md).

## 1. Layers

```
 host firmware (application)       UI, settings, SMS store, phonebook, IPC, file paths
 ─────────────── public API: include/siegsm/*.h, include/siegsm/l23/*.h ───────────────
 src/              L1CTL bridge (l1.c), SMS/USSD codecs, SIM toolkit menu, cell broadcast
 third_party/osmocom/port/inproc/   in-process layer23 glue: L1CTL ring, call, SMS, USSD,
                                    SIM, registration, GPRS, PDP follow-ups
 third_party/osmocom/   build of libosmocore, libosmo-gprs, layer23 (fetched, patched)
 platform/gsm-l1/  layer 1 (TDMA scheduler, DSP commands, AFC/AGC, TX power, PDCH, TCH)
 platform/sim/     SIM protocol (ATR, PPS, T=0)
 ─────────────── port: include/siegsm/port/*.h (implemented by the host) ──────────────
 host firmware (port)              OS primitives, TPU/RF/AFC/DSP/SIM drivers, calibration,
                                   CPU clock requests, temperature, TUN, DNS
```

Rules:

- Code under `src/`, `platform/` and `third_party/osmocom/port/inproc` includes only the C
  library, POSIX headers listed in section 4, SieGSM's own headers and Osmocom's.
  `tools/check_independent.sh` enforces this (section 8).
- SieGSM never names a file path, a device node, a board or a product. Storage belongs to the
  host: SieGSM hands data to callbacks and receives configuration as arguments.
- Hardware is reached only through `include/siegsm/port/l1hw.h` and `port/simhw.h`.

## 2. Who owns what

| Part | Owner |
|---|---|
| TDMA scheduling, DSP command set, calibration parsers, AFC, AGC and power control | SieGSM, `platform/gsm-l1/` |
| SIM protocol: ATR, PPS, T=0, recovery | SieGSM, `platform/sim/` |
| L1CTL bridge, in-process layer23 glue, Osmocom build and patches | SieGSM, `src/`, `third_party/osmocom/` |
| TPU, RF, AFC and SIM register drivers, and their tests on hardware | host, behind `port/l1hw.h` and `port/simhw.h` |
| The DSP service: boot, power, commands, arbitration with audio | host, behind `l1hw_dsp_*` |
| Finding calibration blocks in the phone's partitions; tests of the parsers against real dumps | host, `l1hw_cal_*` |
| Battery, temperature, clock governor, deep sleep | host, behind `port/l1hw.h` |
| Packet interface (TUN), DNS client, libc gaps | host, `SIEGSM_OSMO_PORT_DIR` and `port/net.h` |
| SMS store, SIM cache, settings, IPC, UI, transmission policy | host application |

## 3. Run model

SieGSM runs in three contexts:

1. **Layer 1 interrupts.** The TPU frame and mid-frame interrupts (`l1hw_tpu_irq_attach`,
   `l1hw_tpu_mid_irq_attach`) run the TDMA scheduler. They post `siegsm_sem_t` and never block.
2. **The L1 worker** (`src/l1.c`): takes layer 1 indications with `gsm_l1_work(timeout)` and
   turns them into L1CTL messages for layer23.
3. **The layer23 loop**: Osmocom's `osmo_select_main()`, started by the host through
   `osmo_both_main(argc, argv)`.

In API 1.0 contexts 2 and 3 are threads (the *threaded* mode). The worker is started by
`l1_start()` with POSIX threads; the host starts the layer23 loop in a thread of its own. Cross
thread wake-ups into the layer23 loop use `eventfd` registered as `osmo_fd`s, because that loop
waits in `poll()`.

`l1_start()` asks for `SCHED_FIFO` priority 120 for the worker and falls back to the caller's
scheduling when that is refused.

**Bare-metal and other RTOSes.** libosmocore itself needs `poll()`, `clock_gettime()` and
`malloc()`, which SieGSM cannot remove without forking Osmocom's core. A host without POSIX
therefore supplies a small POSIX subset (section 4). There is no single-loop mode yet:
`gsm_l1_work(0)` runs the layer 1 half without blocking, and the layer23 half is open question Q1.

## 4. What the host provides (port)

### 4.1 C library and POSIX subset

C17 with `<stdint.h>`, `<stdbool.h>`, `<string.h>`, `<stdio.h>` (`printf`/`snprintf`: SieGSM's
report lines go to `stdout`), `<stdlib.h>` (`malloc`). The upper stack (src/, inproc glue,
libosmocore) also uses: `pthread_mutex_*`, `pthread_cond_*`, `pthread_create` (optionally
`SCHED_FIFO`), `eventfd`, `poll`, `clock_gettime(CLOCK_MONOTONIC)`, `usleep`, `getopt_long`,
`<arpa/inet.h>` byte order. The layer 1 and the SIM driver use none of these: only the port
headers below.

Linux and NuttX provide all of it. Libc gaps (missing headers, macros that collide with
Osmocom's names) are filled by the host's **Osmocom port directory** (`SIEGSM_OSMO_PORT_DIR`):

| File | Required | Use |
|---|---|---|
| `config.h` | yes | what an Osmocom `configure` would have found (`HAVE_*`, `PACKAGE_VERSION`) |
| `prefix.h` | no | included before every Osmocom source (`-include`) |
| `include/` | no | extra system headers (shims) |
| `sources.cmake` | no | sets `SIEGSM_OSMO_PORT_SOURCES`: extra C sources linked into `osmo_core` (for FW89 the TUN and the getopt bridge) |

### 4.2 `include/siegsm/port/os.h`

Used by layer 1 and the SIM protocol, including from interrupts:

- `siegsm_sem_t`, `siegsm_mutex_t`: opaque, `SIEGSM_OS_OPAQUE_SIZE` (48) bytes, aligned to 8; the
  port checks with `static_assert` that its types fit.
- `siegsm_sem_init/destroy/post/timedwait` (`post` is interrupt-safe; `timedwait` returns
  `true` when taken).
- `siegsm_mutex_init/lock/timedlock/unlock`.
- `siegsm_time_us()` (monotonic), `siegsm_msleep()`.
- `siegsm_irq_save()`/`siegsm_irq_restore()`: a critical section against the TPU and SIM
  interrupts.

### 4.3 `include/siegsm/port/log.h`

`siegsm_log(level, fmt, ...)` with `SIEGSM_LOG_ERR|WARN|INFO|DEBUG`. Callable from threads, not
from interrupts.

### 4.4 `include/siegsm/port/l1hw.h`

The SGOLD2 radio hardware as layer 1 needs it. The scheduler is SieGSM's; the drivers live with the
host because they share the chip with everything else (interrupt controller, PMIC rails, GPIOs, the
DSP and its XRAM with the audio paths, the clock governor).

- **TPU** (`l1hw_tpu_*`): init, start, stop, publishing event banks, RF telegram slots, the PA
  ramp, frame length, counter, late counts, the frame and mid-frame interrupts. Types and constants
  `L1HW_TPU_*`, `struct l1hw_tpu_event`.
- **RF** (`l1hw_rf_*`): the transceiver, HD155153NP or Bright 6PLA (`l1hw_rf_chip()`), and the
  stock's uplink window and modulator constants (`l1hw_rf_tx_layout()`), channel index ↔ band/ARFCN,
  receive, transmit and end telegrams, gain and its level reference (`l1hw_rf_level_ref()`), up to
  19 init telegrams, the Bright's crystal sub-range for the next init telegrams
  (`l1hw_rf_subrange_set()`), AM loop, board init and stop. `struct l1hw_rf_channel`,
  `struct l1hw_rf_init_telegram`.
- **AFC** (`l1hw_afc_init`, `l1hw_afc_set`).
- **DSP**: the shared memory words and flags (`l1hw_dsp_shared_*`, `l1hw_dsp_flags*`), and the
  DSP service the host shares with its other DSP users: boot (`l1hw_dsp_init`), commands on
  three pipes (`l1hw_dsp_command`, `l1hw_dsp_irq_send/pending/reply`), keeping it powered
  (`l1hw_dsp_power_hold/release`), the XRAM the speech path borrows (`l1hw_dsp_xram_claim/release`)
  and the staging words (`l1hw_dsp_staging_*`). Layer 1 makes the XRAM claim in the frame
  interrupt, so the host's functions must be interrupt-safe.
- **Calibration** from the phone's own EEPROM partitions: `l1hw_cal_eelite(id, …)` and
  `l1hw_cal_eefull(id, …)` read. `l1hw_cal_eefull_write(id, offset, data, len)` writes the stock's
  way, from `gsm_l1_work()`'s thread, and layer 1 uses it for two fields only: the Bright 6PLA's
  sub-range (EEFULL 5436 +0x12, 2 bytes) and the AFC's learning sums (EEFULL 5439 +0x34, 16 bytes).
- **Board**: `l1hw_agc_enabled()`, `l1hw_antenna_detect()`, `l1hw_tx_second_set()`.
- **Sensors, clocks and sleep**: `l1hw_battery_mv()`, `l1hw_temperature_dk()` with
  `l1hw_temperature_status()`, `l1hw_cpu_request(client, level)`, `l1hw_clock_ms_pll(on)`, and
  `l1hw_sleep_client()`, which gives the host's deep sleep layer 1's next wake-up.

Match the RF driver and calibration to the board, and the DSP stream to the hardware mask. The
host's band mask must agree with the channels it can use and the bands layer23 advertises. SieGSM
advertises GPRS class 1 without EGPRS, because its scheduler runs one timeslot; the stock phones
advertise more. The [stock GSM reference](stock-gsm.md#port-the-radio-and-the-sim) maps the port to
the Ghidra and virtual-cell evidence, and its
[packet capability captures](stock-gsm.md#packet-capability-captures) name the images and network
conditions.

Call microphone routing, bias, gain and mute are the host's audio work: see
[stock microphone routing](microphone.md#siegsm-port-behavior-and-gaps) for the hardware paths, DSP
ownership and how to verify them.

The port has no entry for a DSP that the host rebooted. The host restarts layer 1 through the public
API instead: FW89 calls `l1_radio(false)` and then `l1_radio(true)`, see Q7.

### 4.5 `include/siegsm/port/simhw.h`

The SIM interface (USIM UART and its supply): `simhw_init`, `activate`, `off`, `clock_stop`, `clock_start`, `send`, `receive`,
rate and convention, error signalling, counters, diagnostics and `prepare_reset`: the functions the
protocol in `platform/sim` drives.

### 4.6 `include/siegsm/port/net.h`

- `siegsm_net_dns_server(const uint8_t addr[4])`: the first DNS server of an accepted PDP context that
  isn't 0.0.0.0, one call for each answer.
- The packet interface is libosmocore's `osmo_tundev` and `osmo_netdev` API
  (`<osmocom/core/tun.h>`, `<osmocom/core/netdev.h>`). On Linux libosmocore's own `tun.c` and
  `netdev.c` implement it; an embedded host implements the same functions in its port
  directory (FW89: `os/nuttx/siegsm/osmo_tun.c`). Q3 discusses a smaller interface.

### 4.7 Memory

The stack allocates through `osmo_mem` (`include/siegsm/l23/osmo_mem.h`): the C heap first, then a
reserve the host sizes with `osmo_mem_reserve()` (FW89: 48 KiB). The reserve serves requests of up
to `OSMO_MEM_SMALL` (5120 bytes). A host with a heap of its own replaces the clock and the heap
functions with `osmo_mem_set_heap()`; `osmo_mem_test_hooks()` is an alias of it in 1.x.

## 5. Public API

`#include <siegsm/siegsm.h>` gives all of it but `l23_rxqual.h` and `l23_ussd_hooks.h`, which are
included on their own.

| Header | Content |
|---|---|
| `siegsm/siegsm.h` | version macros, `siegsm_version()`, `struct siegsm_config` with the event callbacks, `siegsm_init()` |
| `siegsm/l1.h` | layer 1 lifecycle: `l1_start`, `l1_stop`, radio on/off (`l1_radio`, `l1_radio_off` with a limit for the detach, `l1_radio_set`, `l1_radio_initial`, `l1_radio_on`), tries left of the PIN, PIN2 and their PUKs and whether the PIN is on (`l1_pin_tries`, `l1_pin_on`), reports |
| `siegsm/gsm_l1.h` | layer 1's own API (cells, measurements, channels, temperature state, SIM access through layer 1) |
| `siegsm/sim.h` | SIM card: start, stop, APDU exchange, status with the ATR, preparing a reset |
| `siegsm/sim_info.h` | What is known of the SIM card and how its line has worked, for a diagnostics screen |
| `siegsm/l23/osmo_l23_status.h` | registration state |
| `siegsm/l23/osmo_l23_call.h` | calls: dial, answer, hang up, hold, DTMF, call waiting, multiparty, emergency numbers, re-establishment after a radio link failure |
| `siegsm/l23/osmo_l23_sms.h`, `siegsm/sms.h` | SMS send/receive callbacks, store-on-SIM, the UTF-8 ↔ GSM 7-bit/UCS-2 codec and splitting |
| `siegsm/l23/osmo_l23_ussd.h`, `siegsm/ussd.h` | USSD requests and replies |
| `siegsm/l23/osmo_l23_sim.h` | PIN and PUK entry, changing them, SIM SMS records, reading the card again for `sim_info.h` |
| `siegsm/l23/osmo_l23_waiting.h` | what waits in the network's mailboxes, on the SIM |
| `siegsm/l23/osmo_l23_fdn.h` | fixed dialling: whether the SIM allows a number, switching it, its list |
| `siegsm/l23/osmo_l23_apn.h` | the access point with user and password |
| `siegsm/l23/osmo_l23_network.h` | choosing the network by hand: search, list, choose, back to automatic |
| `siegsm/l23/osmo_l23_channels.h` | the channels of the networks used last, for the next start |
| `siegsm/l23/osmo_l23_time.h` | the network's time, zone and daylight saving |
| `siegsm/l23/osmo_l23_cell.h`, `l23_rxqual.h` | serving and neighbour cells, quality |
| `siegsm/l23/osmo_l23_pdp.h` | GPRS PDP follow-ups (DNS, SNDCP segment size) |
| `siegsm/l23/osmo_l1ctl_inproc.h` | the in-process L1CTL transport (statistics, probes) |
| `siegsm/l23/osmo_exit.h` | the hook Osmocom's `exit()` calls (host wraps `exit`) |
| `siegsm/l23/osmo_mem.h` | the stack's reserve and its statistics |
| `siegsm/stk.h`, `siegsm/cbch.h` | SIM toolkit menu, cell broadcast |

**Events.** API 1.0 delivers application events through the callbacks of `struct
siegsm_config` (radio switched, PIN result, PUK result, the result of another PIN command, network time) and through the registration functions of the l23
headers (`osmo_l23_sms_callbacks`, `osmo_l23_ussd_callback`, …). Callbacks run on SieGSM's
threads (the L1 worker or the layer23 loop) and must not block; the host forwards them to its
own IPC.

**PIN and PUK.** `osmo_l23_sim_pin()` and `osmo_l23_sim_unblock()` queue what the user typed; the
card's answer is `pin_result` or `puk_result`, with the tries left as the card's STATUS counts them
(TS 11.11 9.2.1). `l1_pin_tries()` and `l1_puk_tries()` give the last counts, also for a card that
was blocked before the start. `puk_result` with `SIEGSM_PIN_BLOCKED` means that no PUK try is left:
the SIM is unusable for good. SieGSM never sends a PUK a second time, neither after a failed
exchange nor after a card reset, and logs no PIN and no PUK. An entry the card did not answer, or
answered without a verdict, is `SIEGSM_PIN_ERROR` (or `SIEGSM_PIN_BLOCKED` when no try is left): the
card may have counted it, so its tries are read again and it is not repeated. A PIN the card
accepted is sent once more after a reset of the same card, only with all three tries left; otherwise
the SIM asks for its PIN again, also while registered.

`osmo_l23_sim_code()` gives the card the other PIN commands of TS 11.11: change the PIN, switch the
question for it on and off, change PIN2, and unblock PIN2 with PUK2. It checks lengths and digits
before anything is queued, takes one at a time, and reaches only a card that is read and asks for no
PIN. Each accepted one ends in one `code_result`; nothing is repeated here either. A wrong old PIN
costs a try of that PIN: when it was the PIN's last one, the SIM asks for its PUK as after a start.
`l1_pin2_tries()`, `l1_puk2_tries()` and `l1_pin_on()` tell what the card last said.

**Fixed dialling.** `osmo_l23_fdn_switch()` turns it on and off, `osmo_l23_fdn_write()` changes a place
of the SIM's list, and `osmo_l23_fdn_count()` and `osmo_l23_fdn_get()` read the list, also while it is
off. A change takes PIN2 as the user typed it, once; the card remembers it until its next reset, so
further changes can go without (NULL), and `SIEGSM_PIN_WRONG` then means that it wants PIN2 again.
The end is one `code_result`. After a change without a verdict the card's files are read again.

**Access point.** `osmo_l23_apn_set()` puts a name, with a user and a password for PAP, in place of the
configuration's, before the stack starts or while it runs. A running session ends and starts again.
SieGSM keeps nothing: the host sets it at each start. The password is not logged.

**Choosing the network.** `osmo_l23_network_search()` leaves the present network and makes a list
(`osmo_l23_network_get()`); `osmo_l23_network_choose()` tries one of it, or one the host knows;
`osmo_l23_network_cancel()` and `osmo_l23_network_automatic()` go back. `osmo_l23_network_choice()` tells
the state, and a callback on layer23's thread every change of it. Whatever ends without a registration
goes back to the way and the network from before, so a host may leave at any point. The host keeps
`manual` in the configuration (`network-selection-mode`) if the choice is to outlive a restart; the
network itself is the SIM's last one.

**Known channels.** A start looks first on the channels where it last found its network, from the file
`<name>.ba` beside the VTY configuration, named after its `ms` entry (`1.ba`). SieGSM reads that file and
writes it only when the stack ends. `osmo_l23_channels()` gives its contents for up to four networks, the
newest first, or 0 if nothing has changed since the start. They change with almost every cell, so save
them when the radio goes off, not while it is on. `osmo_l23_channels_valid()` tells a cut file.

**A changed card.** When the SIM reports changed files (SIM Toolkit's REFRESH, kinds 0 to 3), the phone leaves
the network, reads the whole card again and registers. The card is not reset, so no PIN is needed. A
REFRESH during a call is refused, and so is one that asks for a reset.

**Calls.** `osmo_l23_call_hangup()` frees the phone at once: the state is `L23_CALL_ENDED` and another number,
also an emergency number, can be dialled while the network still clears the old call. A request during a
location update waits for its end instead of being refused.

**Network time.** `network_time` reports the time and zone of MM INFORMATION and GMM INFORMATION.
Most networks send them after a location update, many never do. The time is UTC and the zone
includes daylight saving; either may be missing (`has_utc`, `has_zone`), and an element with
impossible digits counts as missing. SieGSM does not judge whether the time is right.
`received_us` is `siegsm_time_us()` at the arrival, for a host that applies the time later.

**Starting the stack (threaded mode).**

```c
static const struct siegsm_config cfg = {
	.api_version = SIEGSM_API_VERSION,
	.radio = on_radio, .pin_result = on_pin, .ctx = NULL,
};
siegsm_init(&cfg);
l1_radio_initial(settings_radio_on);   /* GSM off is the user's setting, the host's to keep */
l1_start();                            /* layer 1 and its worker thread */
osmo_port_set_exit_hook(on_stack_exit);
osmo_mem_reserve(48 * 1024);           /* before the stack's first allocation */
/* the layer23 loop: argv names the VTY configuration the host wrote, wherever it keeps it */
pthread_create(&tid, &attr, stack_thread, NULL);   /* osmo_both_main(argc, argv) */
```

## 6. Decisions

### 6.1 Port headers are link-time functions, events are callbacks

The port (`include/siegsm/port/`) is a set of functions the host defines: no cost, checked by the
linker, usable from interrupts. Application events are callbacks in a config struct, so a host can
route them without global symbols.

### 6.2 Layer 1 is SieGSM's, drivers are the host's

SieGSM is a SGOLD2 stack, so another SGOLD2 firmware reuses the scheduler, the DSP command set, the
calibration parsers and the power control, and writes a small driver set. Register drivers (TPU, RF,
AFC, SIM UART) depend on the chip's interrupt controller, PMIC, GPIO and the host's HAL style, and
their test suites run in the host's bare-metal test image. `port/l1hw.h` has the arguments and units
of FW89's drivers, so FW89's port is mostly forwarding functions.

### 6.3 The in-process glue is SieGSM's

`l1ctl_inproc.c` and the `l23_*.c` adapters use POSIX threads and `eventfd`, which every target that
can run libosmocore has. What is specific to an OS (TUN ioctls, the DNS client, `getopt` macros,
missing libc headers) belongs to the host's port directory.

### 6.4 No paths

SieGSM receives the VTY configuration path in `argv` and stores nothing. SMS, SIM caches and
settings are the host's.

### 6.5 Build

`CMakeLists.txt`: `OSMO_PORT` is `linux` (host programs with the virtual layer 1) or `inproc`
(a firmware: library `siegsm`, layer 1 and SIM in `siegsm_l1`). A firmware sets
`SIEGSM_OSMO_PORT_DIR`. The firmware may instead compile `platform/gsm-l1` and `platform/sim`
in its own build (FW89 compiles them into the NuttX chip library), with `include/` on its path.
Build flags: `SIEGSM_DEBUG` (debug report lines) and `SIEGSM_RECEIVE_ONLY` (a build that never
transmits; FW89 sets it in no image).

The target `siegsm` adds the linker options `--wrap=exit`, `--wrap=_exit`, `--wrap=l23_vty_init` and
`--wrap=osmo_gprs_gmm_prim_set_up_cb`; a firmware that links the libraries by hand needs them too.

## 7. Versioning

`SIEGSM_API_VERSION_MAJOR`, `_MINOR`, `_PATCH` and `SIEGSM_API_VERSION` (`major << 16 | minor
<< 8 | patch`) in `siegsm/siegsm.h`; `siegsm_init()` refuses a config whose `api_version` has a
different major. A changed signature, removed function or changed port function is a major
change; additions are minor. `CHANGELOG.md` lists every change.

## 8. Independence check

`tools/check_independent.sh`:

1. greps `include/`, `src/`, `platform/`, `port/`, `third_party/osmocom/`, `test/host/` and the top
   CMake file for `nuttx/`, `hal/`, `platform/`, `arch/`, `board.h`, `eelite.h` and `fw89`
   includes, `__NuttX__`, `CONFIG_*` (but libosmocore's `CONFIG_NODE`) and `FW89_DEBUG`/
   `FW89_RAMBOOT`; `test/emu/` is left out (a firmware checkout builds it, Q5), and so are the
   documents, which name FW89 as an example;
2. configures the standalone host build in `build/independent` with a *poisoned* include path:
   a directory holding `nuttx/`, `hal/`, `platform/`, `board.h`, `eelite.h` and `pmb887x.h`, whose
   every header is `#error`, given with `-I` and in `CPATH`;
3. builds everything: `siegsm_l1` (`platform/gsm-l1`, `platform/sim` against the port headers
   only), `siegsm_pps`, and with `FW89_OSMOCOM_SRC` the Osmocom libraries, the host programs
   and the inproc glue the unit tests link;
4. runs ctest (the Osmocom tests need the sources and `PYTHON` with pycrate).

## 9. Reference ports and tests

- **Host (POSIX)**: `port/host/` (library `siegsm_port_host`) implements `os.h`, `log.h` and
  `net.h` with POSIX threads, semaphores and clocks (`test/host/port`). Layer 1's unit tests
  (`test/host/platform`) link production sources with fakes of `l1hw.h`, `simhw.h` and `os.h`
  in each test, for the scheduling they check. The host programs `osmo_mobile`, `osmo_modem`
  and `osmo_virtphy` keep using Osmocom's virtual layer 1 over sockets.
- **FW89** keeps its own port (`platform/gsm/` for layer 1 and SIM, `os/nuttx/siegsm/` for the
  Osmocom port directory, which includes NuttX headers and so lives under FW89's `os/`).
- `test/emu/` runs against FW89 images and FW89's emulator driver, from a FW89 checkout (Q5).

## 10. Open questions

[gsm-issues.md](gsm-issues.md) lists the known defects, including the limits of the layer 1
lifecycle.

- **Q1 Step mode.** Everything could run from one loop with a function that runs what is due and
  returns the time to the next timer. (a) Add `siegsm_step()` over `osmo_select_main(1)` and
  `gsm_l1_work(0)`, which needs a patched `main.c` split into init and loop; (b) keep threads as the
  only mode. *Recommendation:* (a) as a minor addition, with a single-thread POSIX shim as a second
  reference port. Only the threaded mode is tested.
- **Q2 Names.** The l23 API has `osmo_l23_*` names. (a) Rename to `siegsm_*` in 2.0; (b) keep.
  *Recommendation:* (a).
- **Q3 Packet interface.** (a) Keep libosmocore's `osmo_tundev` API as the port, which works for any
  host with file descriptors; (b) a callback pair `siegsm_net_rx()`/`siegsm_net_tx()` with SieGSM
  owning the select-loop side. *Recommendation:* (b) in 2.0.
- **Q4 Layer 1 placement.** Settled: section 6.2.
- **Q5 Emulator tests.** `test/emu/` needs FW89's images, emulator driver and board generators.
  (a) Move it to FW89; (b) keep it here and run it from a firmware checkout, as now.
  *Recommendation:* (a).
- **Q6 Report lines.** `src/l1.c` prints `telephony: …` lines with `printf`, which FW89's tests
  match. (a) Route them through `siegsm_log` with a prefix the host chooses; (b) keep stdout.
  *Recommendation:* (a) in 2.0.
- **Q7 DSP reset hook.** A host that reboots a hung DSP restarts layer 1 with the radio switch, so
  layer 1's normal stop runs against a DSP that has lost its state. A pair of stack entries before
  and after the reboot would let layer 1 stop touching the shared memory first. It would be a minor
  addition.
