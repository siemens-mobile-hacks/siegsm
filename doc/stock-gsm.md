# Stock GSM on SGOLD and SGOLD2

Stock GSM reference for a SieGSM port. The survey covers one local image for each of 31
Siemens/BenQ SGOLD-family models or distinct variants. It identifies the radio and subscriber
interfaces, records the GSM command entry points, and compares what stock firmware advertises on
a virtual network. The address index identifies the exact builds. Addresses are hexadecimal ARM
virtual addresses with the Thumb bit cleared, except where a pointer value is explicitly given.

**E71 v45 advertises GPRS class 10 and EGPRS class 10. S68 v52 advertises GPRS class 10 and
omits EGPRS.** Both register and activate an IP context on the same DCS1800 virtual cell. Both
have `+CGEQREQ` and `+CGEQMIN` callbacks. The radio capability must follow the board, usable RF
and DSP modes, and the implemented scheduler. See [packet capability captures](#packet-capability-captures).

An AT entry establishes a command interface. A capability IE establishes a statement sent to
the network. A successful test covers the mode and conditions it exercised. DSP mask, calibration
and product variant all matter. The examples use a private virtual SIM and virtual networks.
[GSM issues and stock compatibility](gsm-issues.md) compares this reference with the current
SieGSM implementation.
[Stock microphone routing](microphone.md) gives the board input, audio script and DSP details
for uplink speech and recording.

## Port the radio and the SIM

| Stage | Required behavior and stock reference |
|---|---|
| Board bring-up | Identify the baseband, RF part, DSP mask, pinmux, clock and PMIC. Enable RF rails before programming the transceiver, and make the TPU-controlled RF outputs safe during handoff. On EL71/S75/S68 the D1094xx stock sequence is RF voltage `0x12`, RF enable `0x01`, RF voltage `0x1A`, RF enable `0x03`. EL71 `rf_enable_secondary_supply` at `A0A744B8` is the separate rail control. See [RF supplies and GPIO][rf] and [EL71 shutdown][rf-off]. |
| RF driver and calibration | Select the chip from the board and its calibration. EL71 `rf_transceiver_select_driver` at `A0984A4C` and E71 `A097ACC8` select the driver. Their registration functions at `A0B20CA0` and `A0B14862` select different transceiver types from the same driver key. The external register telegrams and AFC output differ. Load the user's gain, transmit ramps, I/Q offsets and oscillator model from their own EELITE/EEFULL. Apply the band whitelist to search, assignment and every capability message. `rf_load_band_mask` reads EELITE 299 in EL71 `A0982340`, E71 `A09785BC`, S75 `A099F46C`, S68 `A0B21E78`. The missing-record default is `0x1B` in these builds. See [transceiver variants][bright], [calibration records][cal] and [band mask][bands]. |
| DSP boot | Read the DSP mask and load its matching startup stream from the user's own image. Check the mailbox handshakes and start the stream before using its command ABI. The documented EL71, S75 and S68 donors use mask `0801` with build-specific streams. The S66 control uses mask `0602` and a different payload. The S66 boot transfer is documented through `A0C4A336` and `A0C4A438` in the control image. Obtain the separate GSM command/shared-memory evidence for this mask before using the SGOLD2 contract. See [SGOLD2 DSP boot][dspboot] and [S66 DSP][s66dsp]. |
| Real-time scheduling | Use the TPU frame and mid-frame interrupt, 10,000 TPU ticks per TDMA frame on the documented SGOLD2 setup, and schedule-buffer handoff. Schedule RF and DSP gates against the same frame/slot reference. Update frame counters across hyperframe wrap. Keep the DSP's production and consumption frames distinct. EL71 `tpu_initialize` `A07FE55C`, `tpu_frame_hisr` `A0984F92`, `tpu_publish_event_window` `A0A72520`. See [TPU sequence][l1] and [DSP command transport and result windows][dsp]. |
| Acquisition and idle | Scan allowed bands with calibrated gain, acquire FCCH and SCH, correct time and frequency, read BCCH and its system information, and schedule PCH/AGCH using the serving cell's CCCH layout. Idle needs neighbour power, BSIC and C1/C2 with age and penalty time. EL71 `l1_sync_start` `A0A6C070`, `l1_start_idle_paging` `A0B1F288`, `rr_cell_calculate_c1` `A0DAC56A`, `rr_cell_calculate_c2` `A0DAC5F0`. Preserve the paging schedule during neighbour measurements and CBCH. See [idle measurements and broadcast timing][l1]. |
| Access and dedicated channels | Apply the RACH opportunity and retry rules for combined or non-combined CCCH. Match Immediate Assignment to the request reference and use its start time, timing advance, timeslot, TSC and fixed/hopping channel definition. Establish LAPDm on SDCCH or FACCH, service SACCH power and timing orders, and release back to the serving cell's idle schedule. EL71 `dsp_start_cch_rx` `A0A74EAC`, `dsp_start_cch_tx` `A0A74F04`, `dsp_start_tch26` `A0A74FDC`. Check frame/slot transitions for assignment, handover and RF shutdown. See [air timing][l1], [RF power and AFC][rf] and [GSM implementation results][fw89gsm]. |
| Speech | Schedule TCH/F or TCH/H and the associated FACCH and SACCH. Choose the DSP mode after bearer and channel-mode negotiation. Route the microphone and earpiece through the DSP/PMIC with correct gains and release audio on call teardown. Existing stock EL71/S75 bearer captures offer AMR, EFR, HR and FR. FR and EFR calls completed on the paired emulator. AMR and physical audio have separate verification limits. See [speech capability and captures][caps], [traffic commands][dsp] and [audio routes][audio]. |
| Packet radio | Read SI13 and support one- and two-phase access, Packet Uplink/Downlink Assignment, USF-based dynamic allocation, polling and block ownership, ACK/NACK, retries and TBF release. Keep the timeslot map, DSP slot records, encoding scheme and per-slot TX windows in agreement. EL71 `l1_install_pdch_slot_schedule` `A0A6D4CE`, `dsp_start_pdch` `A0B1FDEA`, `gprs_rlc_process_control_block` `A0E1C4D0`. A circuit page during a TBF may require draining packet responses before changing channel. See [DSP PDCH records][dsp], [packet starting times][l1] and [circuit paging during packet transfer][packet-page]. |
| SIM and boot policy | Power/reset the card and handle ATR, optional PPS and T=0 with correct convention, timeouts and status words. Complete CHV/PIN/PUK state changes, file access and the subscriber authentication exchange through the card. Track removal, refresh, failed start, shutdown and emergency service separately. EL71 `sim_enter_card_state` `A0CC9F00`, `sim_init_card_state` `A0CCB0C6`, `SIMDD_PowerOffCar` `A05797FC`. See [SIM hardware and restart][sim] and [emergency without registration][call]. |

The host implements [`port/l1hw.h`](../include/siegsm/port/l1hw.h) and
[`port/simhw.h`](../include/siegsm/port/simhw.h). The TDMA jobs, DSP request lifecycle,
AFC/AGC and L1CTL transport live in `platform/gsm-l1/` and `src/l1.c`. Use the circuit and
packet procedures in [3GPP TS 44.006][44.006], [44.018][44.018], [44.060][44.060],
[45.002][45.002], [45.003][45.003], [45.005][45.005] and [45.008][45.008], and the SIM interface in [TS 51.011][51.011].

## Services and implementation boundaries

The AT entries below are entry points for analyzing stock behavior or building a conformance
fixture. A SieGSM application can use its [`l23/` APIs](api.md#5-public-api) directly.
`at_<command>_test`, `at_<command>_set`, `at_<command>_get` and `at_<command>_execute` identify
`=?`, `=`, `?` and bare command forms respectively. The existing `at_cops_query` name is the
`=?` scan. `at_cops_get` is the current network query. The data source for each named entry is
the [Ghidra registry](#ghidra-reference-index).

| Function family | Stock evidence and port contract |
|---|---|
| Radio state and registration | `+COPS`, `+CREG`, `+CSQ`, `+CPAS`, `+CIND` and `+CEER`. On EL71 `at_cops_set` `A090DB50` calls `AT_SetGsmNetworkMode` `A09C3F46`. Store the numeric display format separately from the network selection mode. `at_creg_get` `A090DE50` reports the notification setting and mobility state, with location details in mode 2 for home or roaming registration. Keep camp, limited service, location update, TMSI, periodic update, loss of registration and detach distinct. Build operator display from PLMN, SIM and network information. Persist SIM preferred and forbidden networks. EL71 `sim_cache_write_fplmn` is at `A0CE960E`. See [SIM network lists][sim-plmn] and [MM and CC in TS 24.008][24.008]. |
| Identity, PIN and phonebook | `+CPIN`, `+CPUC`, `+CXXPIN`, `+CLCK`, `+CPWD`, `+CRSM`, `+CPBS`, `+CPBR`, `+CPBW`, `+CNUM`, `+CIMI` and `+CGSN`. EL71 `at_cpin_get` `A0910830`, `at_crsm_set` `A0913110`, `at_cpbs_set` `A090E9C8`. Separate blocked card, PIN-required, usable subscriber and FDN policy. Handle per-file SIM status words and choose phone or SIM storage explicitly. Proactive SIM and Toolkit require their own terminal profile, FETCH, terminal response and envelope handling. SieGSM's `stk.h` exposes the menu interface. The stock Toolkit command set per build is unmeasured. See [SIM behavior][sim] and [TS 51.014][51.014]. |
| Authentication and mode transitions | Route authentication via the SIM interface and pass mode changes through RR at the negotiated channel boundary. Keep a mode active for the correct dedicated channel and clear state on release. Stock circuit modes use the DSP interface. Packet protection is a separate LLC operation. Advertise only the modes available across the radio and subscriber stack. See [DSP interface and status][dsp], [SIM][sim] and [TS 43.020][43.020]. |
| Calls | Dial, answer, alert, release, report progress and cause, and handle MT paging. The main `+C…` registry contains `+CHUP`, `+CLCC`, `+CHLD`, `+CRC`, `+CLIP`, `+CLIR` and `+COLP`. `ATD`, `ATA` and `ATH` are basic AT forms. EL71 `at_chup_execute` `A0904050`, `at_clcc_execute` `A0905350`, `at_chld_set` `A0904B3E`. Preserve call identity, pending operations, confirmations and network release. Existing stock paired tests show dial, ring, answer, active call and release. See [stock call tests][emu-paired] and [dedicated signalling][call]. |
| Emergency | Use the emergency setup procedure with the emergency category where applicable. Handle limited service and absent, unready or ready SIM with distinct policy. On EL71 the general classification is `ccala_classify_emergency_setup` `A09C1E8A`, matching via `ccala_match_emergency_number` `A09C19E2` and using card EF-ECC and stock fallback/calibration as documented. Use network acceptance or rejection to complete emergency setup. See [emergency number recognition][emergency] and [stock limited-service observations][call]. |
| Supplementary services and time | `+CCFC`, `+CCWA`, `+CLCK`, `+CLIR`, `+CLIP`, `+COLP`, `+CSSN`, `+CAOC`, `+CAMM`, `+CACM`, `+CTZU` and `+CTZR`. EL71 `at_ccfc_set` `A0916832`, `at_ccwa_set` `A0916976`, `at_cssn_set` `A0904D14`. Forwarding, barring, notification, advice of charge, hold, waiting and multiparty need asynchronous transaction results and service class handling. Track network time and timezone separately from call state. See [TS 24.080][24.080] and [conference lifecycle][conference]. |
| USSD | EL71 `at_cusd_set` `A0917412` and `SendAutoUSSDack` `A0937016`. `+CUSD` is in the surveyed late SGOLD2 `+C…` table. Earlier tables and X75 leave the UI/MMI route as the next place to check USSD. Preserve session identity through originate, prompt/reply, network release and local cancel. Decode DCS and text length at the API before rendering. The stock built-in cell intentionally rejects the CS service request. See [TS 24.090][24.090] and [stock emulator service limits][emu]. |
| SMS and storage | `+CMGS`, `+CMSS`, `+CMGW`, `+CMGD`, `+CMGL`, `+CMGR`, `+CMGF`, `+CPMS`, `+CSCA`, `+CNMI`, `+CNMA`, `+CMMS`, `+CGSMS`. On EL71 `at_cmgs_set` `A091504C` validates PDU length and enters the prompt/data phase. SMS CP and RP references are independent of TPDU delivery status. Route SMS over CS or packet service according to what is enabled. Handle both originated and terminated SMS, GSM-7 and UCS-2, UDH/multipart, status reports, memory-full and SIM/phone stores. EL71 `sms_decode_cp_type` `A0D43B86`, `sms_decode_network_rp_header` `A0D43C68`, `sms_send_mm_release` `A0D9EBC0`. Stock EL71 supports PDU mode on the serial interface. Paired EL71 to S75 delivery reached the handset's phone inbox even though the S75 AT listing selected the SIM store. See [TS 23.040][23.040], [TS 24.011][24.011], [AT SMS/CBS][27.005] and [SMS release and pairing][call]. |
| Cell broadcast | `+CSCB` takes subscription mode, message identifiers and DCS filters. EL71 `at_cscb_set` `A091631E`, `rr_cbch_request_start` `A0D44ECC`, `rr_cbch_process_block` `A0D9A914`. Read CBCH descriptions from SI4, interleave reception with paging, deliver valid blocks and assemble pages. Test both combined and non-combined configurations and page schedules including skips, overlaps and duplicates. See [CBCH scheduling and delivery][cbch] and [TS 23.041][23.041]. |
| Packet attach and contexts | `+CGATT`, `+CGREG`, `+CGCLASS`, `+CGDCONT`, `+CGDSCONT`, `+CGACT`, `+CGPADDR`, `+CGDATA`, `+CGEREP`, `+CGQREQ`/`+CGQMIN`, `+CGEQREQ`/`+CGEQMIN`, `+CGTFT`, `+CGCMOD`, `+CGANS`, `+CGAUTO`. EL71 `at_cgatt_set` `A09076EA`, `at_cgdcont_set` `A090723E`, `at_cgact_set` `A09077B6`. Stock EL71/S75 acknowledge `+CGATT=1` early and the attach can start with the first PDP activation. Track GMM attach and SM context separately. Negotiate APN, PDP type and address, QoS, PCO/DNS, and carry user IP over SNDCP and LLC. Test negotiated QoS, traffic-flow templates and secondary contexts on the network independently of their AT interface. See [emulator PDP evidence][emu-pdp], [TS 24.008][24.008], [TS 44.064][44.064] and [TS 44.065][44.065]. |
| Tethering, CS data and fax | `+CGDATA` is the packet data transition. `+CR` and `+CRC` control call reporting. PPP/data-channel integration, circuit-switched data, HSCSD and fax require separate conformance checks. The S65 service manual lists circuit data/HSCSD and GPRS class 12 in its baseband description, and gives GPRS class 10 in its RF product section. The S65 on-air class remains unverified. The published EL71/S75 Attach Request decodes omit HSCSD and ECSD fields. AT parser and ordinary voice results leave circuit data and fax operation open. See [S65 baseband][s65manual], [S65 RF product description][s65rf] and [TS 27.007][27.007]. |

## Packet capability captures

On 2026-12-19, emulator `902ba35e62`, default DCS1800 ARFCN 512, virtual SIM and the built-in cell.
Ghidra and emulator runs used the same indexed images for C65, E71, ME75, S66, S68 and
S75. The EL71 emulator run used the v45 donor `467c166b2984`. The static index identifies
the separate `es89/EL71` program. This exercise tested registration, GPRS attach and activation
of an IPv4 PDP context. Physical RF power, throughput and the 8PSK data path remain open.

| Stock build | `+CREG` home | `+CGATT` / `+CGREG` | PDP address | MS Radio Access Capability on DCS1800 |
|---|---|---|---|---|
| EL71 v45 | `0,1` | `1` / `0,1` | `10.0.2.15` | Earlier v45 capture, GPRS 10 / EGPRS 10 with 8PSK E2. |
| E71 v45 | `0,1` | `1` / `0,1` | `10.0.2.15` | New capture, GPRS 10 / EGPRS 10 with 8PSK E2. |
| S75 v47 | `0,1` | `1` / `0,1` | `10.0.2.15` | New capture, GPRS 10 / EGPRS 10 with 8PSK E2, matching the earlier v40 capture. |
| S68 v52 | `0,1` | `1` / `0,1` | `10.0.2.15` | New capture, GPRS 10 with EGPRS class and 8PSK power fields absent. |
| C65 v56 | `0,1` | `1` / `0,1` | `10.0.2.15` | New capture, GPRS 10 with EGPRS class and 8PSK power fields absent. |
| ME75 | `0,1` | `1` / `0,1` | `10.0.2.15` | New capture, GPRS 10 with EGPRS class and 8PSK power fields absent. |
| S66 control | No AT response | — | — | Boot stopped at the known data abort `A08255B4`. Static registry only. |

E71, S68 and S75 v47 list GSM E and DCS1800 with GMSK power class 4 and 1 respectively.
All three advertise GERAN feature package 1, DARP and SMS over dedicated and packet channels.
Their attaches omit DTM, extended dynamic allocation, multiple TBF, HSCSD, ECSD and UMTS access technology. For GPRS class 10 the limits are 4 RX slots, 2 TX slots and
5 total in a frame. E71 advertises A5/1. S68 and S75 v47 advertise A5/1 and A5/2. All three advertise GEA/1,
GEA/2 and GEA/3. C65 and ME75 advertise GSM E and DCS1800 with the same GMSK classes, A5/1 and
A5/2, and GEA/1 and GEA/2. See [earlier radio capability captures][caps],
[S66 boot limitation][s66abort] and [TS 24.008 §10.5.5.12 and §10.5.5.12a][24.008].

Run from the FW89 checkout. Use the file named in the index and the appropriate emulator board.
The capture includes test subscriber identity and stays local.

```sh
python3 tools/gsmnet/gsmtap.py capture tmp/stock-e71.pcap --seconds 90 &
capture_pid=$!
python3 tools/emu/emu.py capture stock-e71-gsm --device siemens-e71 --flash "$E71_FLASH" \
    --serial --gsm-gsmtap 127.0.0.1 --script tools/emu/scripts/stock-gprs-attach.txt \
    --out tmp/stock-e71-gsm
kill "$capture_pid"
```

`tools/gsmnet/gsmtap.py` reassembles the uplink LLC UI frames from CS-1 PDTCH blocks.
Decode the SAPI 1 UI payload with GMM PD `0x8`, message type `0x01`, using the GMM Attach
Request decoder. The LLC UI header and FCS are each three bytes in these frames. The E71 and
S75 LLC frames were 45 bytes with a 15-octet MS Radio Access Capability IE value. The S68 frame was
43 bytes with a 13-octet value. C65 and ME75 each sent a 40-byte frame with a 10-octet value.
Decoding used `GMMAttachRequest` from pycrate 0.8.1. Use the
[private Osmocom core][emu-paired] for CC, CP/RP and network supplementary-service checks.

### Band checks and AT forms

With the same E71 and S68 images, the built-in cell gave the following `+CREG?` results.
For this PCS cell, pass both `--gsm-arfcn 600` and `--gsm-pcs1900`. EL71 and S75 had previously
registered on these first three bands and stayed searching on the GSM850 cell. The S66
product filing identifies an 850/1800/1900 variant, so its band plan needs separate evidence.
See [earlier band trials][emu-bands] and [S66 equipment authorization][s66fcc].

| Virtual cell | E71 v45 | S68 v52 |
|---|---|---|
| GSM900 ARFCN 50 | Home, `+CSQ: 24,99` | Home, `+CSQ: 27,99` |
| DCS1800 ARFCN 512 | Home | Home |
| PCS1900 ARFCN 600 | Home, `+CSQ: 25,99` | Home, `+CSQ: 23,99` |
| GSM850 ARFCN 190 | Searching, `+CSQ: 99,0` | Searching, `+CSQ: 99,0` |

On EL71 v45, E71 v45, S75 v47 and S68 v52, the following stock read/test commands gave the
same results after boot on the built-in cell. Reproduce them using `tools/emu/emu.py start`
with `--serial`, then `serial NAME --send 'AT+CMGF=?\r' --expect 'OK'` and equivalent inputs.

| AT form | Result on all four builds |
|---|---|
| `+CPIN?` | `READY` with the usable virtual SIM. |
| `+CMGF=?` | `(0)`, meaning PDU mode. |
| `+CPMS=?` | `MT`, `SM` and `ME` listed for each of the three storage selectors. |
| `+CSCB?` | `0,"",""` at boot. |
| `+CHLD=?` | `(0,1,1x,2,2x,3,4)`. The network decides each actual operation. |
| `+CUSD=?` | `(0-2)`. A successful test form establishes parser support. |
| `+CGCLASS=?` / `+CGSMS=?` | `("B","CG","CC")` / `(0-3)`. |
| `+CGATT?` / `+CGREG?` | `0` / `0,0` before requesting packet service. The handset can already be registered for circuit service. |
| `+CGEQREQ=?` | Parameter ranges for `PPP`, `IP` and `IPV6`, even on S68. The tested PDP session used IPv4. |

## Ghidra reference index

Projects are under `/workspace/ghidra-projects/`. Images were selected from the local clean and
untracked fullflash collections. AX75 and other E-GOLD models are outside this SGOLD survey.
S85 is the local C1F0 image's bootcore tag. M72, C68, C81F, E71A and X75 identify the distinct
build or prototype represented in the available project. Board evidence is required to identify
production hardware for these prototypes. [Full program names and image identifiers][irda-index].

The survey identifies the stock command entries by their own registration records, independent
of code similarity. The `COPS record` column points to a 20-byte record in the primary `+C…`
registry. At `+0x00` is the pointer to the command suffix (`OPS`), at `+0x0C` the flags, and at
`+0x10` the pointer to a packed callback vector. Bits 0–3 of the flags correspond to test, set,
read and execute. Present callbacks appear in that order. On EL71 `A0C3A0C4` has flags `0x07` and
its vector at `A0C390C0` points to `at_cops_query`, `at_cops_set` and `at_cops_get`. The other
record fields and flag bits were outside this check. The registry includes generic service
callbacks, including shared success handlers. Shared handlers retain their original names.

Ghidra verified each named entry against the command suffix, flags, callback slot and executable
address in the imported program, then saved the project. Across 31 programs, 5,202 callback names
were added and 39 existing names were retained. Search by `at_` plus the command/form name. The
RF column identifies a linked driver from the AFC output installer table where available,
using `tools/re/stock_rf.py`. Rows marked `service` use board documentation. `Unknown` means
the older stock has no recognized installer table and the RF part remains unconfirmed. S68 is
the HD155165BP variant of the output-1 path. The HD155155 Bright VE in the service documents
is a different part from the Bright 6PLA. See [RF selection evidence][bright], [S68 schematic][s68rf],
[C65/CX65/CX70/M65 service documentation][c65rf], [S65/SP65 service documentation][sp65rf],
[CX75 schematic][cx75rf] and [M75 service documentation][m75rf].

| Build | Ghidra project folder | Image SHA-256 prefix | COPS record | `at_creg_get` | `l1_start_idle_paging` | Stock RF driver |
|---|---|---|---|---|---|---|
| C65 | `C65` | `eadf85a1ad77` | `A0B46FB8` | `A0A80ECA` | `A126E2D0` | HD155155 (service) |
| C68 | `C68` | `aa7a1271e266` | `A0E2A870` | `A0452150` | — | Bright 6PLA |
| C6V | `C6V` | `cda551c02ade` | `A0AF345C` | `A0A9B3FA` | `A13B3448` | Unknown |
| C72 | `C72` | `147d984a4ec7` | `A0C772E4` | `A0BAA512` | `A128C378` | Unknown |
| C75 | `C75` | `31f91acd7923` | `A05F7BB0` | `A04FBB02` | `A0A814D8` | Unknown |
| C81 | `C81` | `78d722acec0e` | `A0687764` | `A0532458` | `A0B03E4C` | HD155153NP |
| C81F | `C81F` | `8b61f97139a4` | `A068DB34` | `A05473C0` | `A0B13118` | HD155153NP |
| CF75 | `CF75` | `445b2fa47a6c` | `A05FCF34` | `A04FF93E` | `A0A8DA20` | Unknown |
| CL61 | `CL61` | `0e0c8b842a34` | `A0E186BC` | `A04554DC` | — | Bright 6PLA |
| CX65 | `CX65` | `f4a1dbabecdd` | `A0BD3CD8` | `A0B2D3D2` | `A12A7FFC` | HD155155 (service) |
| CX70 | `CX70` | `b07b81a6b822` | `A0C5D8D8` | `A0A8D1C2` | `A128DFE4` | HD155155 (service) |
| CX75 | `CX75` | `5f4925641d15` | `A0637234` | `A052CBE2` | `A0B27FF8` | HD155155 (service) |
| E71 | `E71` | `39a9e1edf510` | `A0C2DB7C` | `A09040CC` | `A0B12C08` | Bright 6PLA |
| E71A | `E71A` | `247ec481b09f` | `A0C23240` | `A08F33A0` | `A0B016B4` | Bright 6PLA |
| EL71 | `es89` | `0c042e2956c6` | `A0C3A0C4` | `A090DE50` | `A0B1F288` | HD155153NP |
| M65 | `M65` | `bdd9420d57ab` | `A0BD4F5C` | `A0B2DD2A` | `A12A88D0` | HD155155 (service) |
| M72 | `M72` | `ad4b6eb6348b` | `A0E43730` | `A0B1EF54` | — | Bright 6PLA |
| M75 | `M75` | `81f0bdcb4d5c` | `A0634524` | `A052ACF6` | `A0B23D30` | HD155155 (service) |
| M81 | `M81` | `c5f62a4d9204` | `A0689FB4` | `A05370DC` | `A0B037F4` | HD155153NP |
| ME75 | `ME75` | `eef0886fa7d6` | `A05F7A28` | `A04FB97E` | `A0A7FDB0` | Unknown |
| S120 | `S120` | `dee1a81e70c3` | `A08615F4` | `A052F54C` | `A0AE989C` | HD155153NP |
| S65 | `S65` | `1b472c292227` | `A0C0D9E0` | `A0B6394E` | `A1359028` | HD155155 (service) |
| S66 | `S66` | `c965c3c0dee4` | `A14FE0EC` | `A137F532` | `A11E9354` | Unknown |
| S68 | `S68v52` | `e4294886869d` | `A0A0CE7C` | `A07B897C` | `A0BBF2F8` | HD155165BP |
| S75 | `S75v47` | `89a5f6b7298f` | `A0BF72F8` | `A092529C` | `A0AED144` | HD155153NP |
| S85 | `S85` | `a5ed23e33272` | `A0675DE0` | `A0510488` | `A0A9B3C8` | HD155153NP |
| SK65 | `SK65` | `5cbcff63f123` | `A05791A4` | `A04AED02` | `A0A3B9B4` | Unknown |
| SL65 | `SL65` | `fc58228cdcb9` | `A0BDB828` | `A0B33632` | `A131EE20` | Unknown |
| SL75 | `SL75` | `ce3fbe81a950` | `A0BFF6A0` | `A0928808` | `A0AF3BE8` | HD155153NP |
| SP65 | `SP65` | `afbbdd0c2c44` | `A0C0863C` | `A0B5E6EE` | `A1350DBC` | HD155155 (service) |
| X75 | `X75` | `944cea453407` | `A022F61C` | `A0775142` | — | HD155153NP |

SGOLD/SGOLDlite rows are C65, C6V, C72, C75, CF75, CX65, CX70, CX75, M65, M75,
ME75, S65, S66, SK65, SL65 and SP65. The other rows are SGOLD2. The paging column
uses the existing verified EL71 symbol correspondence where available. Use each build's
registry and DSP mask to resolve deeper functions when no match is available.

The main registry had 86 recognized `+C…` records on each SGOLD build, 92 on the late
SGOLD2 builds, and 87 on early X75. In this registry X75 adds `+CMUX` to the SGOLD set.
Late SGOLD2 also adds `+CPBF`, `+CSDF`, `+CSGT`, `+CSTF` and `+CUSD`. Basic AT, other
extended command groups and menu-only services are outside those counts. This comparison
cannot settle USSD availability through the handset UI of an older build.

### Additional cross-build landmarks

These entries are existing Ghidra labels correlated from EL71. The S66 entries below use
the same control image as the main index.

| Ghidra function | EL71 | E71 v45 | S75 v47 | S68 v52 |
|---|---|---|---|---|
| `rr_cell_calculate_c1` | `A0DAC56A` | `A0D9FDC6` | `A0DB8BF6` | `A0C0ACF2` |
| `dsp_start_tch26` | `A0A74FDC` | `A0A6B230` | `A0A5AE98` | `A0B590D8` |
| `l1_install_pdch_slot_schedule` | `A0A6D4CE` | `A0A63722` | `A0A53322` | `A0B51562` |
| `sim_enter_card_state` | `A0CC9F00` | `A0CBD75C` | `A0CFD2F0` | `A0B10730` |

S66 has `rr_cell_scan_select_next_channel` at `A0A3AFB8`, `gprs_grr_process` at
`A143F6F0`, `dsp_write_next_frame_words` at `A142B556` and `dsp_modu_init_for_band`
at `A1547A4E`. S66's command-block and interrupt timings still need confirmation on
its own DSP. See [S66 DSP reference][s66dsp].

## Verification before enabling stock parity

| Boundary | Evidence to record |
|---|---|
| RF and fixed/hopping channels | For every board/calibration combination, confirm receiver gain and AFC, usable bands, front-end switching, ramps and actual RF power in a controlled fixture. Capture combined/non-combined CCCH, TCH/F and TCH/H, handover, neighbour sampling and return to idle with known timing advance. Match the EELITE 299 mask to the advertised bands. |
| Speech and circuit services | Verify speech in both directions for each advertised codec and channel mode. Compare a network-confirmed hold, wait, multiparty, forwarding/barring and supplementary-service release, as well as loss of service mid-transaction. Circuit data, fax and HSCSD need a suitable network and bearer measurements. |
| Subscriber and messages | Test SIM absence, PIN state, removal, refresh, network selection and reject recovery. Compare emergency classification to the stock fallback and EF-ECC on a lab cell. For SMS, exercise both transports, modem PDU flow if exposed, phone/SIM storage, per-segment acknowledgement, retry, status report and multipart CBCH alongside paging. For USSD, test both directions, DCS, reply and cancel against a service that accepts USSD. |
| Packet data | Distinguish attach and address allocation from sustained bidirectional data. Exercise PDP release/reconnect, DNS, long packets, retransmissions, paging during packet transfer and every announced coding scheme. Validate multiple concurrent slots, power ramps and 8PSK before exposing stock class 10 or EGPRS in SieGSM. A single-slot GPRS port should announce just that mode. |
| SGOLD portability | Stock C65 and ME75 registered and activated packet service in the virtual radio. Match DSP mask, command acceptance and per-frame result layout for the port on each mask. S65 and S66 boot aborts block equivalent tests with the selected images. See [S65/S66 emulator gap][s66abort] and [existing GSM gaps][gaps]. |

[rf]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1-rf.md
[rf-off]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1-rf.md#rf-shutdown-on-el71
[bright]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1-rf-bright6pla.md
[cal]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1-calibration.md
[bands]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1-calibration.md#band-mask-on-s75-s68-and-e71
[dspboot]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/dsp-boot.md
[s66dsp]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/sgold-s66-dsp.md
[s66abort]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/emu-gaps/2026-12-18-s65-s66-stock-data-abort.md
[l1]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1.md
[dsp]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1-dsp.md
[fw89gsm]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/gsm.md
[caps]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/radio-capabilities.md
[audio]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/audio-scripts.md
[packet-page]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1.md#circuit-paging-during-packet-transfer-on-el71
[sim]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/sim.md
[sim-plmn]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/sim.md#preferred-and-forbidden-networks
[call]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-call.md
[emergency]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-call.md#emergency-number-recognition
[conference]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-call.md#conference-request-lifecycle
[cbch]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1.md#cell-broadcast-on-el71
[emu]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/research/emulator-gsm.md#24-calls-sms-ussd
[emu-pdp]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/research/emulator-gsm.md#22-gprs-attach-and-pdp-context
[emu-paired]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/research/emulator-gsm.md#3-stock-phones-on-the-osmocom-network
[gaps]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/research/gsm-gap-list.md
[irda-index]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/irda.md#ghidra-reference-index
[s65manual]: https://firmware.center/firmware/Siemens/S65%20%28Penelope%29/Service%20Docs/S65%20-%20SRD%20L2.5e.pdf#page=19
[23.040]: https://www.3gpp.org/DynaReport/23040.htm
[23.041]: https://www.3gpp.org/DynaReport/23041.htm
[24.008]: https://portal.3gpp.org/desktopmodules/Specifications/SpecificationDetails.aspx?specificationId=1015
[24.011]: https://www.3gpp.org/DynaReport/24011.htm
[24.080]: https://www.3gpp.org/DynaReport/24080.htm
[24.090]: https://www.3gpp.org/DynaReport/24090.htm
[27.005]: https://portal.3gpp.org/desktopmodules/Specifications/SpecificationDetails.aspx?specificationId=1514
[27.007]: https://portal.3gpp.org/desktopmodules/Specifications/SpecificationDetails.aspx?specificationId=1515
[44.018]: https://www.3gpp.org/DynaReport/44018.htm
[44.060]: https://www.3gpp.org/DynaReport/44060.htm
[44.064]: https://www.3gpp.org/DynaReport/44064.htm
[44.065]: https://www.3gpp.org/DynaReport/44065.htm
[45.002]: https://www.3gpp.org/DynaReport/45002.htm
[45.005]: https://www.3gpp.org/DynaReport/45005.htm
[45.008]: https://www.3gpp.org/DynaReport/45008.htm
[51.011]: https://www.3gpp.org/DynaReport/51011.htm
[51.014]: https://www.3gpp.org/DynaReport/51014.htm
[emu-bands]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/research/emulator-gsm.md#21-registration-operator-signal
[s68rf]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/board-s68.md
[s66fcc]: https://fccid.io/PWX-S66
[s65rf]: https://firmware.center/firmware/Siemens/S65%20%28Penelope%29/Service%20Docs/S65%20-%20SRD%20L2.5e.pdf#page=5
[c65rf]: https://firmware.center/firmware/Siemens/C65%20%28Hera%29/Service%20Docs/SRD_C65_CX65_M65_L25e_R1.2.pdf#page=6
[sp65rf]: https://firmware.center/firmware/Siemens/S65%20%28Penelope%29/Service%20Docs/S65_SP65_L25e_R1.1.pdf#page=7
[cx75rf]: https://firmware.center/firmware/Siemens/CX75%20%28Phoenix%29/Service%20Docs/TD_Repair_CX75%20Diagram%20Set_R1%5B1%5D.0.PDF#page=22
[m75rf]: https://www.hobbielektronika.hu/forum/getfile.php?id=65605#page=7
[43.020]: https://www.3gpp.org/DynaReport/43020.htm
[44.006]: https://www.3gpp.org/DynaReport/44006.htm
[45.003]: https://www.3gpp.org/DynaReport/45003.htm
