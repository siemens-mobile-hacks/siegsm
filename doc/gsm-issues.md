# GSM issues and stock compatibility

Audit of SieGSM `d554d2c` against the [stock GSM reference](stock-gsm.md). Host checks used
production protocol code with fake SIM, radio or clock operations at the port boundary.
The stock comparison uses the identified firmware builds and private virtual cells. Network
acceptance, physical RF performance and behavior on an actual SIM require separate evidence.

## Packet capability uses a fixed band list

**Confirmed in the compiled GMM encoder.** Attach and Routing Area Update both use a fixed
MS Radio Access Capability with E-GSM as the full entry and DCS1800 as an additional access
technology. That payload stays the same when the serving band is PCS1900 or GSM850, or when
board calibration or user settings disable one of the encoded bands. Circuit classmarks and
scan ranges already use the effective bands. A two-phase Packet Resource Request also uses the
actual serving band and its power class. This lets a handset present different band and power
claims during GMM attach and RLC/MAC access. The static capability tests pass because they assert
the fixed bytes independently of the tests for the serving-band encoder.

Stock E71 and S68 registered on both DCS1800 and PCS1900 virtual cells. That makes the PCS case
relevant to the surveyed hardware. The decoded stock capability samples in the survey are from
a DCS1800 cell. For the additional-access-technologies encoding, TS 24.008 §10.5.5.12a requires
the serving band in the first full entry for an ordinary attach or update. See the
[GMM encoder](../third_party/osmocom/patches/gmm-ms-capabilities.patch#L154),
[effective band settings](../third_party/osmocom/port/inproc/l23_bands.h),
[Packet Resource Request encoder](../third_party/osmocom/port/inproc/l23_packet_access.h),
[stock band trials](stock-gsm.md#band-checks-and-at-forms) and [TS 24.008][24.008].

**Acceptance.** With only PCS, DCS, P-GSM or GSM850 enabled, decode actual Attach, RA Update
and Packet Resource Request messages. Confirm that the first full entry and power class follow
the serving cell and the additional entries follow the effective band mask and encoding rules.
Keep the GPRS class at 1 until scheduling supports more slots.

## L1CTL acknowledges work that Layer 1 rejected

**Reproduced with queue refusal.** `L1CTL_CCCH_MODE_REQ` ignores the result of `queue()`, returns
success and sends `L1CTL_CCCH_MODE_CONF` even when `gsm_l1_request()` returns `-ENOBUFS`. Layer 23
can advance with the requested combined or non-combined layout while Layer 1 retains the old
layout. The probe observed one success confirmation with a full-ring response. Which paging or
access window is missed depends on the active layout. See the [CCCH handler](../src/l1.c#L1053),
[Layer 1 request ring](../platform/gsm-l1/gsm_l1.c#L103) and
[stock CCCH and RACH requirements](stock-gsm.md#port-the-radio-and-the-sim).

**Reproduced with TBF reconfiguration.** The bridge stores the new packet timeslot, masks and
uplink assignment fields before it enqueues the change. A rejected TN7 update still changed the
bridge from TN2 to TN7. An accepted downlink mask for TN2 and TN4 also queued only TN2 while
retaining the full mask. With separate or multiple allocated slots, RLC/MAC can therefore act on
an allocation the scheduler cannot run. GPRS class 1 is appropriate for this implementation.
The bridge still needs a coherent response to an incompatible allocation or a full queue. The
establish and release paths also update bridge state before submitting their requests, by code
inspection. See [TBF configuration](../src/l1.c#L1243), [packet establishment](../src/l1.c#L1081),
[packet release](../src/l1.c#L1118) and [slot selection](../include/siegsm/gsm_l1.h#L71).

**Acceptance.** Force queue rejection on CCCH change, packet establish, reconfiguration and
release. Verify that confirmation and bridge state follow what Layer 1 accepted. Cover a valid
single-slot change and the response to a multiple-slot or disjoint allocation under the class 1
profile. The cause of the earlier on-air packet retries remains open. See
[FW89 packet evidence][fw89gaps].

## PIN callback can report a successful verification as a failure

**Reproduced with a SIM response.** A successful GSM VERIFY CHV1 with `91 xx` indicates a pending
proactive command. Osmocom's SIM job handling accepts that status family. SieGSM's higher-level
callback treats any returned status outside `90 xx` and `98 40` as a wrong PIN. The host probe
fed `91 0A` and received `SIEGSM_PIN_WRONG` with two reported retries. Layer 23 still received the
original bytes. The callback estimates retries from a process-global `pin_fails` counter starting
at zero. The estimate uses local attempts and only clears on the `90 xx` branch.
Consequently a card with an earlier failed attempt or a replacement SIM can get a misleading
retry count. Stock EL71 bases its blocked transition on card state. See the
[PIN callback branch](../src/l1.c#L1211), [public event type](../include/siegsm/siegsm.h#L46) and
[stock PIN and blocked state][stockpin].

**Acceptance.** Compare the user-facing result with the card and Layer 23 after `90 00`, `91 xx`,
a wrong PIN, a blocked PIN and a non-CHV card error. Include a card with attempts already spent
and a replacement card. Source retries from card state when available and represent unknown
separately from zero.

## Cell broadcast forgets earlier duplicate headers

**Reproduced in the decoder.** Deliver one complete page for broadcast A, then a different topic
B, then repeat A on the same serving cell. `siegsm_cbch_read()` reports A as the latest message
again. Duplicate matching uses just `latest`, so B removes A from the suppression history.
EL71 `cb_find_cached_header` at `A0D9A70E` iterates cached six-byte page headers. The stock's
whole-page skip decisions use that lookup. See the [duplicate check and assembly](../src/cbch.c#L142)
and [stock header matching][stockcbch].

**Reproduced coding coverage limit.** A wildcard subscription still drops DCS `0x10` and `0x11`.
These TS 23.038 cell-broadcast formats carry an in-band language indicator before GSM-7 or UCS-2
text. `alphabet()` rejects the page before interpretation of its body. This is a standards
coverage issue. The stock header matcher establishes wildcard filtering, while decoding these
specific formats in stock remains unverified. See [the DCS switch](../src/cbch.c#L119) and
[TS 23.038 §5][23.038].

**Acceptance.** Suppress repeated pages across different messages within the appropriate
broadcast geographical scope. Verify delivery of a new update number and of the same serial on a
different applicable scope. Decode both in-band language forms and check the subscription's
language filter and the displayed text.

## Radio lifecycle leaves host resources or status behind

**Clock selection reproduced with port fakes.** `gsm_l1_start()` selects the mixed-signal PLL
before DSP setup. DSP setup failure, scheduler start failure and successful start followed by
`gsm_l1_stop()` all leave the port's last clock selection at PLL. The normal stop turns off TPU
and RF and releases DSP resources. The port receives no corresponding mixed-signal clock release.
The physical power cost is unmeasured. The clock can be shared with audio, so restoring the idle
source needs an ownership rule at the host boundary. See the
[Layer 1 start and stop functions](../platform/gsm-l1/gsm_l1.c#L34) and
[clock hook](../include/siegsm/port/l1hw.h#L340).

**Worker restart by code inspection.** The public `l1_stop()` sets `stopping`, while `l1_start()`
starts a detached worker and waits only while the previous `started` value is zero. Neither value
is reset before a fresh start. After an earlier failure the new call can return the old errno.
After a stop it can report the previous success while the new worker sees `stopping` and exits.
The stop API also offers no completion indication to a host preparing to reboot the DSP. The
radio on/off operations use the running worker, so they have a different lifecycle. See the
[worker](../src/l1.c#L1418), [start and stop API](../src/l1.c#L1484) and
[existing DSP recovery question](api.md#10-open-questions).

**Acceptance.** Inject failures before and after clock selection and verify balanced cleanup.
In a fresh process test start, stop to completion, restart and first-start failure followed by a
retry. No stale result should cross a worker generation. Include a host with another live DSP or
clock user.

## SNDCP keeps an obsolete emulator limit in every port

**Confirmed by code inspection.** FW89 calls `osmo_l23_pdp_sndcp()` when the packet interface
comes up. The helper caps each current SNDCP entity's transmit `N201-U` at 240 octets. The
comment traces the cap to the emulator's old 251-byte LLC receive limit. That emulator issue
is listed as fixed upstream. Ports that call the helper still generate extra segments for
longer payloads when the peer negotiated a larger value. The throughput effect is unmeasured.
See [SieGSM's cap](../third_party/osmocom/port/inproc/l23_pdp.c),
[FW89's call site][tun] and [the upstream emulator fix][llcfix].

**Acceptance.** Verify current emulator and private core transfers with long uplink and downlink
packets. Record the negotiated limit, the actual segment sizes and throughput under the same
channel conditions.

## Remaining stock features

| Area | Stock reference and current SieGSM boundary |
|---|---|
| Multislot and EDGE | E71 v45, EL71 v45 and S75 v47 advertise GPRS and EGPRS class 10. C65, ME75 and S68 advertise GPRS class 10. SieGSM's production packet scheduler runs one PDCH with CS-1 through CS-4 and its GMM claims class 1. Multislot windows, per-slot uplink/RF power and EGPRS coding are separate capabilities to validate across boards. Keep the advertised limits until that work is verified. See [stock packet captures](stock-gsm.md#packet-capability-captures) and [PDCH layer](../platform/gsm-l1/l1_pdch.c). |
| Packet SMS | The observed stock attaches offer SMS over both dedicated and packet channels. SieGSM delivers SMS through the CS path and advertises only that transport. The GMM patch documents the missing packet SMS SAPI. Preserve the existing RP-ACK and storage contract when checking a packet path. See [GMM network capability](../third_party/osmocom/patches/gmm-ms-capabilities.patch#L121) and [SMS receive bridge](../third_party/osmocom/port/inproc/l23_sms.c#L42). |
| Speech and circuit data | Stock EL71/S75 offer AMR, EFR, HR and FR. The SieGSM TCH mode table handles FR, EFR and HR with their applicable channel layouts. AMR and circuit data modes are outside that table. Stock S65 documentation includes circuit data and HSCSD, with live stock acceptance still unverified here. Verify AMR on both rate classes and a compatible lab network before advertising it. See [stock speech and data evidence](stock-gsm.md#services-and-implementation-boundaries) and [mode table](../include/siegsm/gsm_l1.h#L166). |
| USSD, supplementary services and Toolkit | The public USSD API only reports a transaction started by the host, and replies use the digit/`*`/`#` input alphabet. Network-originated sessions and broader text replies are outside that API. `stk.c` implements SET UP MENU and DISPLAY TEXT. Stock `+CUSD`, call forwarding, waiting, and barring entry points are useful comparison anchors. Their presence establishes the interface, with service acceptance and the complete Toolkit profile still unmeasured on each build. See [USSD ownership and input validation](../third_party/osmocom/port/inproc/l23_ussd.c), [Toolkit implementation](../src/stk.c) and [stock services](stock-gsm.md#services-and-implementation-boundaries). |
| CBCH channel layouts | `cbch_si4()` accepts only serving-carrier, non-hopping subchannel 2 on supported combined and SDCCH/8 timeslots. Existing captures verify specific layouts. Additional subchannels, hopping or off-carrier reception need test cells and verified DSP windows. See [SI4 selection](../src/cbch.c#L98) and [stock CBCH scheduling][stockcbch]. |
| AFC and SGOLD | This SieGSM revision computes a temperature-based initial AFC value and writes it for search or startup. The stock EL71 feeds frequency estimates into a tracking loop during idle and dedicated operation. Establish residual frequency and timing on hardware. The SGOLD S66 `0602` mask needs its own command and shared-word validation before reusing the SGOLD2 setup. See [current AFC code](../platform/gsm-l1/l1_afc.c#L51), [stock AFC tracking][stockafc] and [S66 DSP][s66dsp]. |

Twelve targeted host tests passed at the audited revision, including band and GMM capabilities,
packet access, paging and attach, PDCH, TCH, CBCH and USSD. Additional checks injected queue
refusal and SIM status at L1CTL, supplied synthetic CBCH messages and observed clock selection
through fake port hooks.

[Microphone routing and port gaps](microphone.md#siegsm-port-behavior-and-gaps) tracks the
separate voice input and recorder findings, including FW89's missing S68 handset call route.

[24.008]: https://www.etsi.org/deliver/etsi_ts/124000_124099/124008/17.09.00_60/ts_124008v170900p.pdf
[23.038]: https://www.etsi.org/deliver/etsi_ts/123000_123099/123038/18.00.00_60/ts_123038v180000p.pdf#page=13
[fw89gaps]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/research/gsm-gap-list.md#network-regressions
[stockpin]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-call.md#emergency-number-recognition
[stockcbch]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1.md#block-and-subscription-checks
[llcfix]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/emu-gaps/README.md#fixed-upstream
[tun]: https://github.com/siemens-mobile-hacks/FW89/blob/main/os/nuttx/siegsm/osmo_tun.c#L439
[stockafc]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1-rf.md#the-afc-loop-from-the-dsps-frequency-word-to-the-afcval-2026-12-19
[s66dsp]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/sgold-s66-dsp.md

## Follow-up, 2026-12-19

The original observations above refer to the audited revision. The following
changes are covered by the host tests and the FW89 virtual-cell comparison.

* `osmocom.l1_bridge` checks that a rejected CCCH change has no confirmation,
  packet establish, release and TBF state follow successful queue submission,
  and class 1 rejects multiple or disjoint slots. VERIFY CHV1 status 91 xx
  now reports success. Retry estimates and non-CHV errors remain open.
* `osmocom.cbch` checks A/B/A suppression, a changed cell, and in-band
  language handling for DCS 10 and 11 hex. The history holds 16 complete
  bulletins per cell. Full geographical-scope and expiry logic remain open.
* `osmocom.plmn_bcd` covers blank SIM location and routing records as well
  as two- and three-digit network codes. Decimal recoding of FF FF FF had
  produced 66 55 61 in both location updating and packet attach.
* The transmit ramp builder refuses an invalid channel index, a missing
  correction entry, out-of-range sensor states and a profile shift beyond
  12 bits. FW89's calibration tests exercise these paths and the dynamic
  gain and power sweeps. See FW89 doc/research/gsm-rf-comparison.md for
  the capture procedure, observed deviations and measurement limits.

## EL71 field test, 2026-12-20

The 38-second boot in the device log used FW89 f1e97b12 and SieGSM 3947f8e.
It ended with a shutdown request. The following findings concern this capture only.

* The SIM accepted 64 clocks per ETU. GET RESPONSE stopped after 15 bytes and
  an 80-byte READ BINARY stopped after 65. Recovery SELECTs failed. The receiver
  recorded 34 hardware overruns, zero software ring overruns. The source of
  the service delay remains unknown. Each recovery used to restart the fast
  PPS budget. The driver now keeps that budget across resets, reaching the
  372-clock fallback after two fast activations. A fresh start resets the
  budget. The reset log includes the resulting ETU. The driver test injects
  partial reads and checks the complete response, recovery count and next start.
* During packet access, the phone switched to a PDCH on a downlink assignment
  at frame 419650 before checking the recipient. RLC/MAC then reported an
  unknown TLLI. No uplink blocks were requested before release. RLC/MAC now
  checks for a local downlink recipient or pending uplink access before
  requesting the channel. The host test sends a foreign assignment before
  valid downlink and single-block uplink assignments.
* Six circuit and three packet RACH confirmations had no matching request
  reference among the logged assignments. The first circuit attempt failed
  before the packet channel switch. The capture ended during the second.
  A local confirmation precedes the TX window decision and cannot establish
  reception at the base station. Earlier logs omit extended assignments and
  rejects. The debug trace now shows their references, the expected reference
  for each request and a blocked TX window count in the cell report even
  before PDCH use. The T/D flag distinguishes packet and circuit assignments.

On the next handset run, check whether a successful read follows fallback,
compare request references with grants and rejects, and check the change in
the blocked count across access. If no window is blocked and no grant or
reject matches, a corresponding test cell trace is needed to tell whether
the cell decoded the access burst. No RF parameters changed in this fix.

## E71 and EL71 access follow-up, 2026-12-20

The E71 log pair starts about 197 seconds after boot and ends at
shutdown around 331 seconds. No SIM startup is visible. Of 2,407
lines, 1,390 are page notices and 798 are assignments. None of the
19 RACH confirmations matches a logged assignment, even when looking
for the same access byte in the following 320 frames. Six location
updates end in a local RR release. Each of the 65 failed PDCH
establishment messages immediately follows an assignment with request
byte 0x7f. These are consistent with the premature channel request
fixed after the EL71 test. The E71 trace lacks the recipient and
cannot establish ownership of those assignments.

The eight-bit access command had the serving BSIC and the sequence
selector interchanged. Both are zero on the original Osmocom test
cell. The stock EL71 and E71 write the serving BSIC at DSP word 0xCC
and selector zero at 0xC9. The correction applies to circuit and
packet access. On an isolated BSIC 47 cell the previous EL71 image
failed to obtain a grant, while the corrected image registered and
reached an outgoing call. Neither handset log identifies the live
cell's BSIC, so this result does not establish the sole cause on air.

The debug trace now prints the serving BSIC, counts pages and packet
grants, and samples the first eight and every 128th of each to retain
boot history. It preserves recent packet request matches, circuit
grants, extended assignments, rejects, the last page before a paging
response and packet grants in the release observation window. The
sampling affects logging only.

A second independent fault affected E71. With the access word
layout corrected, the E71 still used EL71 modulator constants and
sent valid access bursts 3.25 symbols early. Stock E71 v45 registered
on that cell at half a symbol early. Restoring the E71 MODU_INIT
constants moved FW89 to a quarter-symbol early. It registered,
completed an outgoing full-rate call with normal clearing, returned
to idle and attached to GPRS. The S75 and S68 ninth parameter also
differs from EL71 in stock and now follows the transmitter layout.
