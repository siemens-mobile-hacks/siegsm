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

## 2. Inventory of former FW89/NuttX dependencies (siegsm aaa3fed)

| What | Where it was | Kind | Goes to |
|---|---|---|---|
| `hal/src/{tpu,rf,afc,sim}` and `hal/include/hal/*.h` | siegsm | FW89 HAL drivers (registers via bsp `pmb887x.h`, `hal/os.h`, `hal/pmic.h`, `hal/gpio.h`, `board.h`) | FW89 `hal/`; reached by the L1 through `port/l1hw.h`, `port/simhw.h` |
| `test/hal/suites/{afc,rf,sim,tpu}.c` | siegsm | FW89 haltest suites (bare-metal image) | FW89 `test/hal/suites/` |
| `test/host/platform/test_rf_power.c` | siegsm | test of `hal/src/rf` with FW89 boardgen | FW89 `test/host/platform/` |
| `test/host/platform/test_l1_{afc,agc,modu}.c` | siegsm | calibration parsers run on a real fullflash through FW89's EELITE reader and board regions | FW89 `test/host/platform/` |
| L1 calls `hal_tpu_*`, `hal_rf_*`, `hal_afc_*`, `hal_dsp_shared_*`, `hal_dsp_flags*` | platform/gsm-l1 | HW | `l1hw_tpu_*`, `l1hw_rf_*`, `l1hw_afc_*`, `l1hw_dsp_*` |
| L1 calls FW89 `platform/dsp.h` (`dsp_init`, `dsp_command`, `dsp_irq_*`, `dsp_xram_*`, `dsp_staging_*`, `dsp_power_*`): the DSP shared with audio, XRAM claims | platform/gsm-l1 | HW + DSP arbitration | `l1hw_dsp_*` (the host arbitrates the DSP between SieGSM and its own users) |
| `fw89_board()` regions + `eelite_find`/`eefull_read` | l1_afc.c, l1_agc.c, l1_txpower.c | calibration storage | `l1hw_cal_eelite`, `l1hw_cal_eefull` |
| `fw89_board_is(FW89_PHONE_S68)` (AGC off) | l1_agc.c | board quirk | `l1hw_agc_enabled()` |
| `FW89_GPIO_RF_ANT_DET`, `FW89_GPIO_OPEN_CLOSE_SW1/2` | l1_txpower.c | board GPIO | `l1hw_antenna_detect()`, `l1hw_tx_second_set()` |
| `power_battery_read`, `power_temperature_read`, `power_temperature_status` | gsm_l1.c, l1_afc.c, l1_txpower.c | ADC | `l1hw_battery_mv`, `l1hw_temperature_dk` |
| `cpu_request(CPU_CLIENT_L1/RADIO/SIM, level)` | l1_sched.c, card.c | clock governor | `l1hw_cpu_request` |
| `hal_clock_ms_pll` | gsm_l1.c | clock | `l1hw_clock_ms_pll` |
| `hal_sem_*`, `hal_mutex_*`, `hal_time_us`, `hal_msleep`, `hal_irq_save/restore` | gsm-l1, sim | OS | `port/os.h` (`siegsm_sem_*`, `siegsm_mutex_*`, `siegsm_time_us`, `siegsm_msleep`, `siegsm_irq_save/restore`) |
| `hal_log` | gsm-l1, sim | logging | `port/log.h` (`siegsm_log`) |
| `hal_sim_*` | platform/sim | HW | `port/simhw.h` (`simhw_*`) |
| `FW89_RAMBOOT`, `FW89_DEBUG` | gsm_l1.h, l1.c | build flags | `SIEGSM_RECEIVE_ONLY`, `SIEGSM_DEBUG` (FW89 defines them from its own) |
| `platform/include/platform/{gsm_l1,sim}.h` | siegsm | SieGSM's own API under FW89's include namespace | `include/siegsm/gsm_l1.h`, `include/siegsm/sim.h` |
| `third_party/osmocom/port/nuttx/api/*.h`, `include/osmo_l23_pdp.h`, `port/api/osmo_mem.h` | siegsm | SieGSM's in-process API filed under "nuttx" | `include/siegsm/l23/` |
| `third_party/osmocom/port/nuttx/{l1ctl_inproc,l23_*}.c` | siegsm | OS-neutral glue (POSIX threads, eventfd) | `third_party/osmocom/port/inproc/` |
| `l23_pdp.c`: NuttX `dns_add_nameserver` | siegsm | resolver | `port/net.h` (`siegsm_net_dns_server`) |
| `osmo_tun.c` (NuttX `/dev/net/tun`, `TUNSETIFF`, `SIOCADDRT`) | siegsm | network interface | FW89 `os/nuttx/siegsm/`; SieGSM's packet interface is libosmocore's `osmo_tundev`/`osmo_netdev` API (section 4.6) |
| `osmo_nuttx.h` (getopt macros), `osmo_port.c` getppid/getopt part, `config.h`, `include/{arpa/telnet.h,linux/ip.h,linux/tcp.h}` | siegsm | NuttX libc gaps | FW89 `os/nuttx/siegsm/` (`SIEGSM_OSMO_PORT_DIR`) |
| `osmo_port.c` socket/telnet/backtrace stand-ins | siegsm | libosmocore without sockets | stays: `third_party/osmocom/port/inproc/osmo_stubs.c` |
| `OSMO_PORT=nuttx` in CMake, `-Wl,--wrap=exit,_exit,l23_vty_init` | siegsm | build | `OSMO_PORT=inproc` + `SIEGSM_OSMO_PORT_DIR` |
| `/data/telephony/both.cfg`, SMS store, SIM cache | FW89 `services/telephony` | storage | already FW89's; after D113 `/data/fw89var/…`. SieGSM has no path |
| reserve allocator (`port/osmo_mem.c`, D112) | siegsm | memory | stays; heap = C `malloc`, replaceable (section 6.5) |
| services/telephony (bus, settings, UI events) | FW89 | IPC | FW89; SieGSM reports through callbacks (section 5) |
| `test/emu/**` (emulator payloads and scripts) | siegsm | FW89 integration tests | stay for now, run from a FW89 checkout (section 9) |
| `os/nuttx/arch/pmb887x/Make.defs`, `tools/fw89.py nuttx_sources`, `os/bare/build.sh`, FW89 `CMakeLists.txt` | FW89 | build glue | FW89 (updated for the new paths) |

## 3. Run model

SieGSM has two execution contexts besides interrupts:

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

**Bare-metal and other RTOSes.** libosmocore itself needs `poll()`, `clock_gettime()` and
`malloc()`; nothing SieGSM can remove without forking Osmocom's core. A host without POSIX
therefore supplies a small POSIX subset (section 4), which on a superloop is a few hundred lines
(eventfd as counters, `poll()` over them without blocking). The step API below lets such a host
run everything from one loop; it is specified here and is the next API addition (1.1, see open
question Q1):

```c
/* Runs what is due without blocking: layer 1 indications, then one non-blocking pass of the
 * layer23 loop (timers and ready fds). Returns the milliseconds until the next timer, or
 * SIEGSM_STEP_IDLE. */
int siegsm_step(void);
```

`gsm_l1_work(0)` already is the layer 1 half of it.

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

Used by layer 1 and the SIM driver, including from interrupts:

- `siegsm_sem_t`, `siegsm_mutex_t`: opaque, `SIEGSM_OS_OPAQUE_SIZE` bytes, aligned to 8; the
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

The SGOLD2 radio hardware as layer 1 needs it. The layer stays in SieGSM (it is the SGOLD2 DSP's
layer 1, see Q4), the drivers live with the host because they share the chip with everything
else (interrupt controller, PMIC rails, GPIOs, DSP and its XRAM with the audio paths, clock
governor):

- **TPU** (`l1hw_tpu_*`): init, start, stop, publishing event banks, RF telegram slots, the PA
  ramp, frame length, counter, late counts, frame and mid-frame interrupts. Types and constants
  `L1HW_TPU_*`, `struct l1hw_tpu_event`.
- **RF** (`l1hw_rf_*`): the transceiver (`l1hw_rf_chip()`: the transmit window's timing;
  `l1hw_rf_subrange_set()`: the Bright's crystal sub-range for the next init telegrams),
  channel index ↔ band/ARFCN, receive/transmit telegrams, the end telegrams, gain, init
  telegrams, AM loop, board init/stop. `struct l1hw_rf_channel`, `struct l1hw_rf_init_telegram`.
- **AFC** (`l1hw_afc_init`, `l1hw_afc_set`).
- **DSP**: the shared memory words and flags (`l1hw_dsp_shared_*`, `l1hw_dsp_flags*`), and the
  DSP service the host shares with its other DSP users: boot (`l1hw_dsp_init`), commands on
  three pipes (`l1hw_dsp_command`, `l1hw_dsp_irq_send/pending/reply`), keeping it powered
  (`l1hw_dsp_power_hold/release`), the XRAM the speech path borrows (`l1hw_dsp_xram_claim/release`)
  and the staging words (`l1hw_dsp_staging_*`).
- **Calibration** read from the phone's own EEPROM partitions: `l1hw_cal_eelite(id, …)`,
  `l1hw_cal_eefull(id, …)`; one write, the Bright 6PLA's sub-range into EEFULL 5436 +0x12 the
  stock's way (`l1hw_cal_eefull_write(id, offset, data, len)`, from `gsm_l1_work()`'s thread).
- **Board**: `l1hw_agc_enabled()`, `l1hw_antenna_detect()`, `l1hw_tx_second_set()`.
- **Sensors and clocks**: `l1hw_battery_mv()`, `l1hw_temperature_dk()` with
  `l1hw_temperature_status()`, `l1hw_cpu_request(client, level)`, `l1hw_clock_ms_pll(on)`.

Match the RF driver and calibration to the host's board and the DSP stream to the
hardware mask. The host's band mask must agree with the channels it can use and the
bands Layer 23 advertises. SieGSM's single-slot scheduler advertises GPRS class 1
without EGPRS. Stock E71 v45 and S75 v47 advertise GPRS and EGPRS class 10, while
stock S68 v52 advertises GPRS class 10 with the EGPRS fields absent. The
[stock GSM reference](stock-gsm.md#port-the-radio-and-the-sim) maps the port to the
Ghidra and virtual-cell evidence. Its [packet capability captures](stock-gsm.md#packet-capability-captures)
identify the exact images and network conditions.

Call microphone routing, bias, gain and mute are host audio responsibilities. See
[stock microphone routing and SieGSM integration](microphone.md#siegsm-port-behavior-and-gaps)
for the hardware paths, DSP ownership and verification steps.

The other direction, the host telling layer 1 about the hardware, has one planned entry (Q7):
when the host's DSP service recovers a hung DSP (reboots it under the audio users and layer 1),
layer 1 must drop its DSP state and restart its scheduling. That is a stack function the port
calls, declared next to the port in `l1hw.h` (e.g. `void l1hw_event_dsp_reset(void)`, callable
from the host's DSP recovery thread), not an application callback in `struct siegsm_config`.

### 4.5 `include/siegsm/port/simhw.h`

The SIM interface (USIM UART and its supply): `simhw_init`, `activate`, `off`, `send`, `receive`,
rate and convention, error signalling, counters, `prepare_reset` — the functions the protocol in
`platform/sim` drives.

### 4.6 `include/siegsm/port/net.h`

- `siegsm_net_dns_server(const uint8_t addr[4])`: a DNS server from an accepted PDP context.
- The packet interface is libosmocore's `osmo_tundev` and `osmo_netdev` API
  (`<osmocom/core/tun.h>`, `<osmocom/core/netdev.h>`). On Linux libosmocore's own `tun.c` and
  `netdev.c` implement it; an embedded host implements the same functions in its port
  directory (FW89: `os/nuttx/siegsm/osmo_tun.c`). Q3 discusses a smaller interface.

### 4.7 Memory

The stack allocates through `osmo_mem` (`include/siegsm/l23/osmo_mem.h`): the C heap first, then
a reserve the host sizes with `osmo_mem_reserve()` (FW89 D112: 48 KiB). Hosts with a heap of
their own replace the heap functions with `osmo_mem_set_heap()`.

## 5. Public API

`#include <siegsm/siegsm.h>` gives all of it.

| Header | Content |
|---|---|
| `siegsm/siegsm.h` | version macros, `siegsm_version()`, `struct siegsm_config` with the event callbacks, `siegsm_init()` |
| `siegsm/l1.h` | layer 1 lifecycle: `l1_start`, `l1_stop`, radio on/off (`l1_radio`, `l1_radio_set`, `l1_radio_initial`), reports |
| `siegsm/gsm_l1.h` | layer 1's own API (cells, measurements, channels, temperature state, SIM access through layer 1) |
| `siegsm/sim.h` | SIM card: power, ATR, APDU exchange, PIN state, restart |
| `siegsm/l23/osmo_l23_status.h` | registration state |
| `siegsm/l23/osmo_l23_call.h` | calls: dial, answer, hang up, hold, DTMF, call waiting, multiparty, emergency numbers |
| `siegsm/l23/osmo_l23_sms.h`, `siegsm/sms.h` | SMS send/receive callbacks, store-on-SIM, the UTF-8 ↔ GSM 7-bit/UCS-2 codec and splitting |
| `siegsm/l23/osmo_l23_ussd.h`, `siegsm/ussd.h` | USSD requests and replies |
| `siegsm/l23/osmo_l23_sim.h` | PIN entry, SIM SMS records |
| `siegsm/l23/osmo_l23_cell.h`, `l23_rxqual.h` | serving and neighbour cells, quality |
| `siegsm/l23/osmo_l23_pdp.h` | GPRS PDP follow-ups (DNS, SNDCP segment size) |
| `siegsm/l23/osmo_l1ctl_inproc.h` | the in-process L1CTL transport (statistics, probes) |
| `siegsm/l23/osmo_exit.h` | the hook Osmocom's `exit()` calls (host wraps `exit`) |
| `siegsm/l23/osmo_mem.h` | the stack's reserve and its statistics |
| `siegsm/stk.h`, `siegsm/cbch.h` | SIM toolkit menu, cell broadcast |

**Events.** API 1.0 delivers application events through the callbacks of `struct
siegsm_config` (radio switched, PIN result) and through the registration functions of the l23
headers (`osmo_l23_sms_callbacks`, `osmo_l23_ussd_callback`, …). Callbacks run on SieGSM's
threads (the L1 worker or the layer23 loop) and must not block; the host forwards them to its
own IPC.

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

The port (`include/siegsm/port/`) is a set of functions the host defines, as FW89's `hal/os.h`
is: zero cost, checked by the linker, usable from interrupts. Application events are callbacks
in a config struct so a host can route them without global symbols.

### 6.2 Layer 1 stays; drivers go

SieGSM is a SGOLD2 stack. The TDMA scheduler, DSP command set, calibration parsers and power
control are SieGSM's. Register drivers (TPU, RF, AFC, SIM UART) depend on the chip's interrupt
controller, PMIC, GPIO and the host's HAL style, and their test suites run in the host's
bare-metal test image, so they belong to the host. `port/l1hw.h` mirrors the drivers one to one
(same arguments, same units), so FW89's implementation is a set of forwarding functions and the
emulator-verified behaviour is unchanged.

### 6.3 The in-process glue is SieGSM's

`l1ctl_inproc.c` and the `l23_*.c` adapters are not NuttX code: they use POSIX threads and
`eventfd`, both present on every target that can run libosmocore. They move from
`port/nuttx` to `port/inproc`. What *is* NuttX (TUN ioctls, DNS client, getopt macros, libc
header gaps) moves to the host's port directory.

### 6.4 No paths

SieGSM receives the VTY configuration path in `argv` and stores nothing. SMS, SIM caches and
settings are the host's (FW89 D113: `/data/fw89var`).

### 6.5 Memory hooks

`osmo_mem_test_hooks()` becomes `osmo_mem_set_heap()` (clock and heap functions), a port hook,
not only a test aid. The old name stays as an alias in 1.x.

### 6.6 Build

`CMakeLists.txt`: `OSMO_PORT` is `linux` (host programs with the virtual layer 1) or `inproc`
(a firmware: library `siegsm`, layer 1 and SIM in `siegsm_l1`). A firmware sets
`SIEGSM_OSMO_PORT_DIR`. The firmware may instead compile `platform/gsm-l1` and `platform/sim`
in its own build (FW89 compiles them into the NuttX chip library), with `include/` on its path.
Build flags: `SIEGSM_DEBUG` (debug report lines), `SIEGSM_RECEIVE_ONLY` (no transmitter; FW89's
RAM boot).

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
   `FW89_RAMBOOT`; `test/emu/` is left out (a firmware checkout builds it, Q5);
2. configures the standalone host build in `build/independent` with a *poisoned* include path:
   a directory holding `nuttx/`, `hal/`, `platform/`, `board.h`, `eelite.h`, `pmb887x.h` whose
   every header is `#error`, given with `-I` and in `CPATH`;
3. builds everything: `siegsm_l1` (`platform/gsm-l1`, `platform/sim` against the port headers
   only), `siegsm_pps`, and with `FW89_OSMOCOM_SRC` the Osmocom libraries, the host programs
   and the inproc glue the unit tests link;
4. runs ctest (48 tests with the Osmocom sources and `PYTHON` with pycrate).

## 9. Reference ports and tests

- **Host (POSIX)**: `port/host/` (library `siegsm_port_host`) implements `os.h`, `log.h` and
  `net.h` with POSIX threads, semaphores and clocks (`test/host/port`). Layer 1's unit tests
  (`test/host/platform`) link production sources with fakes of `l1hw.h`, `simhw.h` and `os.h`
  in each test, for the scheduling they check. The host programs `osmo_mobile`, `osmo_modem`
  and `osmo_virtphy` keep using Osmocom's virtual layer 1 over sockets.
- **FW89** keeps its own port (`platform/gsm/` for layer 1 and SIM, `os/nuttx/siegsm/` for the
  Osmocom port directory, which includes NuttX headers and so lives under FW89's `os/`).
- `test/emu/` runs against FW89 images and FW89's emulator driver; it stays in SieGSM for now
  (see Q5).

## 10. Open questions

See [GSM issues and stock compatibility](gsm-issues.md) for verified behavior at
the radio, SIM and Layer 23 interfaces, including limits of the current lifecycle.

- **Q1 Step mode.** Options: (a) add `siegsm_step()` over `osmo_select_main(1)` and
  `gsm_l1_work(0)`, needing a patched `main.c` split into init and loop; (b) leave threads as the
  only mode. *Recommendation:* (a) in 1.1, with a single-thread POSIX shim as a second reference
  port; not done in 1.0 because FW89's emulator tests are the only acceptance test and they run
  threaded.
- **Q2 Names.** The l23 API keeps its `osmo_l23_*` names in 1.0. Options: (a) rename to
  `siegsm_*` in 2.0; (b) keep. *Recommendation:* (a), once the branches that change these
  headers (SIM restart, STK menu) have landed.
- **Q3 Packet interface.** Options: (a) keep libosmocore's `osmo_tundev` API as the port (now);
  (b) a callback pair `siegsm_net_rx()/siegsm_net_tx()` with SieGSM owning the select-loop side.
  *Recommendation:* (b) in 2.0; (a) works for any host with file descriptors.
- **Q4 Layer 1 placement.** Options: (a) layer 1 in SieGSM, drivers in the host (chosen);
  (b) drivers in SieGSM too; (c) layer 1 in the host. *Recommendation:* (a), as the owner asked:
  another SGOLD2 firmware reuses the scheduler and calibration and writes a small driver set.
- **Q5 Emulator tests.** `test/emu/` needs FW89's images, emulator driver and boardgen.
  Options: (a) move to FW89 `test/emu/siegsm/`; (b) keep in SieGSM, run from a firmware checkout.
  *Recommendation:* (a) after the branches editing them land; (b) meanwhile.
- **Q6 Report lines.** `src/l1.c` prints `telephony: …` lines with `printf`, which FW89's tests
  match. Options: route through `siegsm_log` with a level and a `"l1"` tag, or keep stdout.
  *Recommendation:* keep in 1.0 (tests), move in 2.0 with a prefix the host chooses.
- **Q7 DSP reset hook.** FW89's DSP hang recovery (branch fw89-audio-dsp2, in progress) will
  restart layer 1 after rebooting the DSP. Options: (a) a stack entry in `l1hw.h` the host calls
  after the reboot (layer 1 goes back to its power-scan state and reports the radio off/on as
  usual); (b) a pair before/after the reboot, so layer 1 stops touching shared memory first;
  (c) the host stops and restarts layer 1 through the public API (`gsm_l1` stop/start).
  *Recommendation:* (b) if the recovery can wait for layer 1 to quiesce (it already has to for
  the speech path's XRAM), else (a); the shape follows what that branch reports, as a 1.x minor
  addition (no break: new symbol, `SIEGSM_API_VERSION_MINOR` + 1).
