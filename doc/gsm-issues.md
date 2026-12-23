# GSM issues and stock compatibility

Known defects and limits of SieGSM, and the stock features it does not have. The
[stock GSM reference](stock-gsm.md) holds the evidence for the stock side. Questions seen in FW89 on
its test network (uplink silence after a TBF release, reselection and GMM, half rate, reassignment)
are in [FW89's list][fw89open]. Host tests and virtual cells do not show how a real network, a real
SIM or the RF hardware behaves.

## Packet capability uses a fixed band list

**Confirmed in the compiled GMM encoder.** Attach and Routing Area Update send a fixed MS Radio
Access Capability: E-GSM as the full entry and DCS1800 as an additional access technology. It stays
the same when the serving band is PCS1900 or GSM850, and when calibration or settings disable one of
the encoded bands. The circuit classmarks, the scan ranges and the two-phase Packet Resource Request
do follow the effective bands or the serving band, so the phone can claim different bands and power
classes during GMM attach and RLC/MAC access. The capability tests assert the fixed bytes and pass.

This matters on real hardware: stock E71 and S68 registered on both DCS1800 and PCS1900 virtual
cells. TS 24.008 §10.5.5.12a requires the serving band in the first full entry for an ordinary
attach or update. The decoded stock samples are from a DCS1800 cell only. See the [GMM encoder
patch](../third_party/osmocom/patches/gmm-ms-capabilities.patch) (`encode_ms_ra_acc_cap`), the
[effective bands](../third_party/osmocom/port/inproc/l23_bands.h), the [Packet Resource Request
encoder](../third_party/osmocom/port/inproc/l23_packet_access.h), the [stock band
trials](stock-gsm.md#band-checks-and-at-forms) and [TS 24.008][24.008].

**Done when:** with only PCS, DCS, P-GSM or GSM850 enabled, the decoded Attach, RA Update and Packet
Resource Request have the serving cell's band and power class in the first full entry and the
effective bands in the additional ones. The GPRS class stays 1 until the scheduler runs more slots.

## Radio lifecycle leaves host resources or status behind

**Clock selection, reproduced with port fakes.** `gsm_l1_start()` selects the mixed-signal PLL
before the DSP setup. A failed DSP setup, a failed scheduler start and a normal `gsm_l1_stop()` all
leave the PLL selected; the stop turns off TPU and RF and releases the DSP. The power cost is not
measured. Audio can share the clock, so giving it back needs an ownership rule at the host boundary.
See [gsm_l1.c](../platform/gsm-l1/gsm_l1.c) and `l1hw_clock_ms_pll()` in
[l1hw.h](../include/siegsm/port/l1hw.h).

**Worker restart, by code inspection.** `l1_stop()` sets `stopping`, and `l1_start()` waits only
while `started` is zero; nothing resets either. So a start after a failed one can return the old
errno, and a start after a stop can report the earlier success while the new worker sees `stopping`
and exits. `l1_stop()` also gives no sign of completion, which a host about to reboot the DSP would
need. `l1_radio()` uses the running worker and is not affected. See [l1.c](../src/l1.c) and
[Q7 of the API](api.md#10-open-questions).

**Done when:** failures before and after the clock selection leave it balanced, and one process can
start, stop to completion, start again, and retry after a failed first start, with another user of
the DSP or the clock alive.

## SNDCP segments are capped at 240 bytes

`osmo_l23_pdp_sndcp()`, which FW89 calls when the packet interface comes up, caps every SNDCP
entity's transmit N201-U at 240 octets. The reason was a 251-byte limit on received LLC frames in
the emulator's cell, which is [fixed upstream][llcfix]. Longer packets are still split into more
segments than the peer's negotiated value needs; the cost in throughput is not measured. See
[l23_pdp.c](../third_party/osmocom/port/inproc/l23_pdp.c) and [FW89's call][tun].

**Done when:** the current emulator and an Osmocom core pass long uplink and downlink packets
without the cap, with the negotiated limit, segment sizes and throughput recorded.

## Seen on real phones, not explained

- **SIM receiver overruns.** An EL71's card at 64 clocks per ETU lost bytes in long responses, with
  34 hardware overruns and none in the software ring. What delayed the receiver is unknown. The
  driver recovers: the fast PPS budget lasts across card resets, so after two fast activations it
  falls back to 372 clocks per ETU, and only a fresh start restores the budget. The reset log line
  gives the resulting ETU. Whether a real card then reads completely is not confirmed.
- **RACH without a grant.** On live cells, access requests of an E71 and an EL71 matched no logged
  assignment. Two faults that could cause it are corrected (the word order of the eight-bit access
  command, and the E71's modulator constants), but neither log identified the cell's BSIC, so they
  are not proven to be the whole cause. A local RACH confirmation comes before the transmit window
  is decided and does not show that the base station heard the burst.

To diagnose a missing grant, take a debug build's log and compare each request's reference with the
grants, extended assignments and rejects, and the change of `blocked=` (transmit windows refused) in
the `telephony: cell trace` line across the access. With no window blocked and no matching answer,
only a trace of the cell can tell whether it decoded the burst. The log samples pages and packet
grants: the first eight and every 128th, with more kept around a release.

## Remaining stock features

| Area | Stock reference and SieGSM's limit |
|---|---|
| Multislot and EDGE | E71 v45, EL71 v45 and S75 v47 advertise GPRS and EGPRS class 10; C65, ME75 and S68 advertise GPRS class 10. SieGSM's scheduler runs one PDCH with CS-1 to CS-4, its GMM claims class 1, and a multiple-slot allocation is refused. Multislot windows, power per uplink slot and EGPRS coding each need validation across boards before the claim changes. See the [stock packet captures](stock-gsm.md#packet-capability-captures) and [l1_pdch.c](../platform/gsm-l1/l1_pdch.c). |
| Packet SMS | The stock attaches offer SMS over dedicated and packet channels. SieGSM carries SMS on the circuit-switched path only and advertises only that, because LLC's SAPI 7 is not handled. A packet path has to keep the RP-ACK and storage contract. See the [capability patch](../third_party/osmocom/patches/gmm-ms-capabilities.patch) and [l23_sms.c](../third_party/osmocom/port/inproc/l23_sms.c). |
| Speech and circuit data | Stock EL71 and S75 offer AMR, EFR, HR and FR. SieGSM's TCH mode table has FR, EFR and HR; AMR and circuit data are missing. Stock S65 documentation includes circuit data and HSCSD, not verified live. Verify AMR on full and half rate before advertising it. See [stock speech and data](stock-gsm.md#services-and-implementation-boundaries) and `gsm_l1_tch_type()` in [gsm_l1.h](../include/siegsm/gsm_l1.h). |
| USSD, supplementary services and Toolkit | The USSD API reports only transactions the host started, and requests and replies take only digits, `*` and `#`. Sessions the network starts and text replies are missing. `stk.c` implements SET UP MENU and DISPLAY TEXT. The stock's `+CUSD`, call forwarding, waiting and barring entry points are anchors for comparison; whether the services work, and the complete Toolkit profile, were not measured per build. See [l23_ussd.c](../third_party/osmocom/port/inproc/l23_ussd.c), [stk.c](../src/stk.c) and [stock services](stock-gsm.md#services-and-implementation-boundaries). |
| Cell broadcast | `cbch_si4()` accepts only subchannel 2 on the serving carrier without hopping: SDCCH/4 on timeslot 0 or SDCCH/8 on timeslots 1–3. Other layouts need test cells and verified DSP windows. The decoder suppresses repeats with a history of 16 complete messages per cell; it does not handle the full geographical scope or expiry. See [cbch.c](../src/cbch.c), the [stock's header matching and scheduling][stockcbch] and [TS 23.038 §5][23.038]. |
| SGOLD | Only SGOLD2 is supported. The SGOLD S66's `0602` DSP mask needs its own command and shared-word validation before the SGOLD2 setup can be reused. See [S66 DSP][s66dsp]. |

The AFC tracks the network as the stock does; the residual frequency and timing on hardware are not
measured. See [l1_afc.c](../platform/gsm-l1/l1_afc.c) and [the stock's loop][stockafc].

[Microphone routing](microphone.md#siegsm-port-behavior-and-gaps) has the open points of the voice
input and the recorder, including FW89's missing S68 handset call route.

[24.008]: https://www.etsi.org/deliver/etsi_ts/124000_124099/124008/17.09.00_60/ts_124008v170900p.pdf
[23.038]: https://www.etsi.org/deliver/etsi_ts/123000_123099/123038/18.00.00_60/ts_123038v180000p.pdf#page=13
[fw89open]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/gsm.md#open
[stockcbch]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1.md#block-and-subscription-checks
[llcfix]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/emu-gaps/README.md#fixed-upstream
[tun]: https://github.com/siemens-mobile-hacks/FW89/blob/main/os/nuttx/siegsm/osmo_tun.c
[stockafc]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1-rf.md#the-afc-loop-from-the-dsps-frequency-word-to-the-afcval
[s66dsp]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/sgold-s66-dsp.md
