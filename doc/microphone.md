# Stock microphone routing and SieGSM integration

The host selects and powers the microphone route. SieGSM establishes the GSM traffic channel
and gives the DSP the negotiated speech mode. The DSP carries uplink speech independently of
the L1CTL signalling path. This bridge rejects `L1CTL_TRAFFIC_REQ`. A connected call and a working downlink can
therefore coexist with a silent uplink. The stock sound recorder provides a second check of
capture and encoding without a network. It can select a different ADC path from the call.
See the [L1CTL bridge](../src/l1.c#L1342).

This survey uses one image from each of the [31 indexed SGOLD-family builds](stock-gsm.md#ghidra-reference-index),
Ghidra ARM function matches, service schematics and stock emulator captures. Register and command
values in `0x` notation are hexadecimal. DSP command numbers are decimal. The measurements use
synthetic audio. Analog gain, microphone bias under load and speech quality on physical handsets
remain unverified here.

## Board input paths

| Board | Handset microphone | Wired headset and routing implications |
|---|---|---|
| EL71 | `XG1901` `MIC1A/B` through AC coupling to the baseband AFE `MICP1/MICN1`. The handset receives bias via `MICBIAS_F` from `VMICP`. | `MICEA/B` goes to `MICP2/MICN2`. The connector exposes microphone and microphone return on pins 9 and 8. The PMIC's microphone inputs are unused. Use the separate headset selector and input pair. See [EL71 diagram set][el71-board], PDF pp. 6, 9, 11 and 13. |
| E71 | The E71 diagram set shows `XG1901`, `MIC1A/B` and `VMICP`/`MICBIAS_F` on the corresponding AFE path. | The diagram's baseband sheet routes `MICEA/B` to `MICP2/MICN2`. Use the E71 script at `A080A686`. Its receive-side FM multiplexer is a separate circuit. See `TD_Repair_E71 Diagram Set_R1.0.pdf` pp. 7, 10, 12 and 16 and [E71 board notes][e71-board]. |
| S68 | `XG1901` `MIC1A/B` to `MICP1/MICN1` through 33 nF. `VMICP` through R1930 470 Ω supplies `MICBIAS_F`, filtered by C1931 2.2 µF. R1926/R1927 2.2 kΩ feed the handset pair. `VMICN` is `GND_MIC`. | `MICEA/B` through 33 nF to `MICP2/MICN2`, with R1524/R1525 2.2 kΩ for bias. The PMIC mic pins terminate at test pads. See [S68 board notes, fact 48][s68-board]. |
| S75 | `XG1901` `MIC1A/B` is AC-coupled to **both** the SGOLD2 AFE and PMIC. On the AFE side, C1071/C1070 feed `MICP1/MICN1`. On the PMIC side, C1321/C1322 feed `MIC1A/MIC1B`. The PMIC supplies `MICBIAS_F`. | The headset pair is also wired to both ICs. The baseband uses C1075/C1074 into `MICP2/MICN2`. The PMIC uses C1323/C1324 into `MICEA/MICEB`. The PMIC codec's serial audio passes through W2182 on the real board. The handset-call and recorder software select different configurations. See `S75_schematic.PDF` pp. 8, 11, 13, 16 and 28, [S75 board notes][s75-board] and [recorder trace below](#recording-reference). |
| C65 | The PMIC's `MIC1A/MIC1B` receive the handset pair through C1321/C1322 and the PMIC provides `MICBIAS_F`. The SGOLD microphone ADC pins go to test pads in this drawing. | The headset uses the PMIC `MICEA/MICEB` pair. The SGOLD2 AFE input wiring cannot be applied to this board. See local service drawing `C65_Diagram Set_V8.pdf` pp. 14, 16–18. |
| S66 | The Cingular manual documents sound recording. The S65/SP65 service drawings can orient the search for the mic pair and bias circuit. The S66 net assignments and capture configuration still need S66-specific evidence. | The 0602 DSP boot and speaker tests are known. The SGOLD2 mask 0801 microphone and frame-transfer sequence needs a separate check on S66. See [S66 user manual][s66-manual], [S65/SP65 mic circuit][s65-mic] and [S66 DSP][s66-dsp]. |

For S75, check the selected ADC and I2S direction for each stock route. The external amplifier and mic client
in the routing interpreter is another accessory path. A passive wired headset and an
accessory with a remote amp or microphone can need different setup and teardown. Bluetooth
SCO uses a digital route. Measure uplink audio through the active SCO route to test microphone
transport. See [routing accessory client][routes]
and [stock Bluetooth survey][bluetooth].

## Stock call sequence

1. Establish the TCH with the correct speech mode. The DSP pipe 0 `TCH_26` command (9) configures
   the radio channel and its frame jobs. Stock EL71 `dsp_start_tch26` is `A0A74FDC` and
   `dsp_voiceband_on` at `A0A751BA` sends voiceband command 15 over pipe 2.
2. Apply the host audio path when the call's audio state requests it. Stock traces put the
   start of the call voiceband route after TCH establishment, while the caller was still
   alerting in one trace. Preserve separate states for TCH active, audio open, held, muted,
   and released. A host also needs audibly correct timing for alerts and local ringback.
3. Use the stock board script's `Format=Call` and `SMVoice=Freq08`. Set the handset, wired or
   Bluetooth action and its accessory selector. The script's open/join, update, leave and off
   requests may configure DSP graphs, volume and mic mode, PMIC muxes and an accessory client.
   Serialize pipe 1/2 uses and respect the script's wait and acknowledgement semantics.
4. Close or switch the route on loss of audio ownership, call release or accessory change.
   Verify the bias and source after the change. Keep the DSP, XRAM and clock owned by any
   surviving user. A mute is distinct from a release. Its effect should be tested on the
   peer's uplink recording while downlink, DTMF and call control continue.

Stock EL71 `audio_routing_execute_command` at `A04B33E0` maps script opcode `0x2A` to
pipe 1 command 42 with one word. The helper at `A0985DF4` has the historical Ghidra name
`dsp_control_synth`. In the audio script this opcode is `DSetMicM`. The literal normal
call-open value is zero and the call-off value is one in the four simulated handset routes.
`AudioMute=Uplink` changes the open branch, which omits that normal command. The open/off
literals alone are insufficient to implement a live toggle. EL71 `at_cmut_set` at `A090CF98`
checks call state and forwards the requested value, and `at_cmut_get` at `A090CFC8` reports it.
Those entry points and the script selectors are references for tracing mute in an active call.
See [stock TCH and voiceband trace][l1-dsp] and [routing script format and commands][routes].

The simulator used the stock scripts' own selector values with other selectors at defaults.
The table lists the microphone-related subset of the open path. `DCONF_2S` is pipe 1 command 37.
Its first two words identify the form. Load the required full parameter set from the phone's
own script. The normal and muted graphs need separate tests on each board.

| Donor | Handset call `DCONF_2S` first two words per command | Call PMIC input mux `0x57` | Handset AMR recording input path |
|---|---|---|---|
| EL71 v45 | `0060 8004`, then `0000 4000` | No write on handset open. Wired stereo writes `0x18`. | Same baseband profile forms. No PMIC input write during the traced recording start. |
| E71 v45 | `0060 8004`, then `0000 4000` | Handset `0x03`, wired stereo `0x18`. | Same baseband profile forms. Recorder start traced. |
| S68 v52 | `0060 8004`, then `0000 4000` | No write on handset open. Wired stereo writes `0x18`. | Same baseband profile forms. Recorder start traced. |
| S75 v47 | `0060 8004`, then `0060 4000` | Handset `0x03`, wired stereo `0x18`. | `000C 0001` form. The script and trace configure the PMIC ADC path, including `0x4B = 0x50` and `0x5C = 0x72`. The hardware return travels through W2182. |

`tools/audio_scripts.py sim FULLFLASH --entry on,off --sel Format=Call --sel Action=PlaySpk`
reproduces the selector comparison from the FW89 checkout. For the other cases select
`Action=PlayWired` with `WiredAcc=HsetSt`, `AudioMute=Uplink`, or `Format=AMR` with `Action=Record`.
A selectable script branch establishes a software path to examine. Board and accessory checks
establish which paths are available on a given variant.
See [stock script details and traced scenarios][routes].

## Recording reference

On EL71 mask 0801 the AFE mic ADC fills its capture side of the sample ring. The DSP voice
memo path assembles an uplink PCM frame of 160 samples at 8 kHz, 20 ms. In the mask ROM
`P:68ED` copies the PCM from `D:3CAE` to `D:3C0E` and the recorder at `P:6A58` encodes it.
`VM_CMD` 25 on pipe 2 starts or stops the recorder. The ROM handler `P:2AF9` saves the mode.
`P:68A6` dispatches record and playback. The mode word has record in bit 8, play in bit 9,
and AMR mode in bits 12–14. In the traces EL71/E71 send `0x4100` for recording and S75/S68
send `0x7100`. The exact bitrate is selected by that AMR mode and separate from the speech
mode negotiated on a call.

The emulator models capture as the lower 64-word AFE ring and playback as the upper 64 words.
Its capture path requires transmit start in `BCON` and `TALK`, an enabled bias and the selected
MIC1 or MIC2 input in `VTXCTRL`. The model decodes gain and bias separately for AFE versions 1
and 2. On the ARM side the stock audio route selects these resources through DSP commands and
the board script. The emulator register model is useful for tracing selection, with physical
voltage and gain measurements still needed. See [QEMU AFE model][emu-afe].

In the EL71 trace the DSP raises COM flag `0x4000` every 20 ms. The ARM reads the compressed
frame from shared word `0xF0` (`0xF60011E0`, DSP `D:EDB0`), then clears the flag. Do that
before accepting the next frame. `voice_memo_consume_capture_frame` checks flag 14, reads
the frame's type to select its length, copies it through the configured callback, accounts for
20 ms and clears the flag. `voice_memo_rotate_capture_buffer` supplies or retires the buffer
when its limits are reached. The direct PCM tap described above is a mask ROM location. Its
read timing, CPU traffic and coexistence with speech are unverified. The voice memo DSP work
area and traffic/audio decode scratch overlap. A recorder used during a call needs its own
arbitration and a verified capture path. See [EL71 recorder and DSP disassembly][recorder].

| Stock build, emulator `902ba35e62` | Evidence |
|---|---|
| EL71 v45 | The copied stock image recorded synthetic 1 kHz through the AFE. The reconstructed AMR was 313 frames and carried 1 kHz for 6.24 s at −13.3 dBFS. Handset playback carried it for 6.18 s at −36.6 dBFS with the feed set to −12 dBFS. Trace starts `VM_CMD 0x4100` at guest 35.350 s. |
| E71 v45 | After dismissing Startup Assist, Extras → Sound recorder → Record sent `VM_CMD 0x4100` at guest 82.401 s. The 404 frames reconstructed from the DSP reads carried 1 kHz for 8.02 s at −18.6 dBFS. |
| S68 v52 | The stock recorder saved a six-second AMR clip and sent `VM_CMD 0x7100` at guest 44.768 s. The 305 frames reconstructed from the DSP reads carried 1 kHz for 6.08 s at −14.7 dBFS. This result comes from the encoded recording. |
| S75 v47 | The stock recorder opened and saved a clip. At guest 41.254 s it sent `VM_CMD 0x7100`, with its PMIC/serial capture setup in the trace. The 299 reconstructed frames had no injected tone above −70 dBFS. The upstream board has no wired QEMU microphone input for this path. |
| S66 | Manual evidence and DSP boot/speaker notes. The stock control has a known emulator boot abort, so live microphone evidence is unavailable for this donor. See [S65/S66 boot issue][s66-abort]. |

For a recorder check under the main emulator, use the FW89 `tools/emu/emu.py` driver with
`--mic INPUT.wav --wav --trace-io DSP,PMIC --trace-time --gsm off`. Keep
`tools/emu/micfeed.py INPUT.wav --freq 1000 --level -12` appending samples while capture is
active. The QEMU WAV input begins at the file's end when the device opens it. Record via the
stock menus, stop, play the saved clip and inspect `build/run/NAME/audio.wav` with
`tools/emu/audio.py tone --freq 1000 --min-duration 4`. Traces record I/O and side effects.
To check capture independently of handset playback, reassemble the ARM reads beginning at
`0xF60011E0` between record start and stop. A byte read of the first address marks the next
frame in the traced builds. Apply the little-endian read values at their offsets, use the AMR
frame type to determine the byte count, and decode the complete frames. The captures above
were decoded with FFmpeg. See [RFC 4867 §5 for the AMR file header and frame layout][amr-file].
A tone captured through a software input measures the route and encoder, leaving physical
bias, ADC gain, acoustics and noise floor for hardware tests. See [upstream microphone model status][emu-mic],
[S68 recorder manual][s68-manual] and [FW89 paired audio tests][emu-gsm].

## Ghidra references

The addresses below are ARM code with the Thumb bit cleared. The project folders and exact
image SHA-256 prefixes are in the [stock GSM index](stock-gsm.md#ghidra-reference-index).
The EL71 Ghidra source is `es89/EL71`.

| EL71 Ghidra function | Address | Role |
|---|---|---|
| `audio_routing_select_script` | `A0510B80` | Select script by HW ID, with the documented optional EELITE override. |
| `audio_routing_execute_command` | `A04B33E0` | Dispatch microphone, DSP graph and PMIC route commands. |
| `voice_memo_init_capture_ops` | `A06E0E5A` | Install the capture callback table. |
| `voice_memo_start_capture` | `A06E0B36` | Submit runtime command 25, seven words, on DSP pipe 2. |
| `voice_memo_pause_capture` | `A06E0B04` | Submit mode zero and keep the state needed to resume. |
| `voice_memo_finish_capture` | `A06E0A80` | Send stop and publish final capture accounting. |
| `voice_memo_rotate_capture_buffer` | `A06E0CE4` | Hand off a filled capture buffer or close when no next buffer is available. |
| `voice_memo_consume_capture_frame` | `A06E0DA0` | Consume a ready frame. The trace's first flag test is at `A06E0DB8`. |

The two address columns below identify entry points with verified relocatable matches.
Six voice memo names were saved on EL71 and 66 matching names were saved across 13 other
projects. The 31-image scan recognized 11 routing tables with this script format. A dash
means the scanner or a unique function match gave no address. It leaves the feature and
older interpreter or DSP layout open. S85 is the `C1F0` build.

| Build | Ghidra project folder | Stock route table | `voice_memo_start_capture` | `voice_memo_consume_capture_frame` |
|---|---|---|---|---|
| C65 | `C65` | — | — | — |
| C68 | `C68` | `A0DFD112` | — | `A01BF6C8` |
| C6V | `C6V` | — | — | — |
| C72 | `C72` | — | — | — |
| C75 | `C75` | — | — | — |
| C81 | `C81` | `A040487A` | `A031D01A` | `A031D284` |
| C81F | `C81F` | `A0414EA2` | `A032024E` | `A03204B8` |
| CF75 | `CF75` | — | — | — |
| CL61 | `CL61` | `A0DE956A` | — | — |
| CX65 | `CX65` | — | — | — |
| CX70 | `CX70` | — | — | — |
| CX75 | `CX75` | — | — | — |
| E71 | `E71` | `A080A686` | `A01B82F2` | `A01B855C` |
| E71A | `E71A` | `A080407E` | `A01B6C02` | `A01B6E6C` |
| EL71 | `es89` | `A081112E` | `A06E0B36` | `A06E0DA0` |
| M65 | `M65` | — | — | — |
| M72 | `M72` | — | `A052979A` | `A0529A04` |
| M75 | `M75` | — | — | — |
| M81 | `M81` | `A04076EA` | `A031ED5A` | `A031EFC4` |
| ME75 | `ME75` | — | — | — |
| S120 | `S120` | — | `A03EAE5A` | — |
| S65 | `S65` | — | — | — |
| S66 | `S66` | — | — | — |
| S68 | `S68v52` | `A03BD822` | `A030230A` | `A0302574` |
| S75 | `S75v47` | `A03F8CF2` | `A030C802` | `A030CA6C` |
| S85 | `S85` | — | `A03DBECE` | — |
| SK65 | `SK65` | — | — | — |
| SL65 | `SL65` | — | — | — |
| SL75 | `SL75` | `A03FD042` | `A030CA3E` | `A030CCA8` |
| SP65 | `SP65` | — | — | — |
| X75 | `X75` | — | — | — |

## SieGSM port behavior and gaps

| Finding | Evidence and a check for completion |
|---|---|
| **The host opens the microphone route.** | SieGSM's `l1_tch_frame_start()` applies the traffic mode to the DSP and claims XRAM. `l1hw.h` exposes DSP commands, XRAM and power hooks. A host implementing audio binds call state to a board route, manages mute and PCM capture, keeps DSP power and route ownership balanced and surfaces audio-route failures. Verify a live uplink with a known input on each claimed board. See [traffic channel startup](../platform/gsm-l1/l1_tch.c#L303), [DSP port hooks](../include/siegsm/port/l1hw.h#L251) and [FW89 host audio callback][fw89-audio]. |
| **The XRAM hook's declared context disagrees with its callers.** | The port header labels `l1hw_dsp_xram_claim()` as thread context. `on_frame()` calls `l1_tch_frame_start()`, which invokes the claim or release through `tch_xram()`. FW89's hook uses an IRQ-protected counter. A portable host that uses a blocking lock based on the header could stall the frame handler. Check first TCH setup, reassignment and release with a port that asserts execution context. Specify the required IRQ-safe contract or complete arbitration before the frame interrupt needs it. See [frame handler](../platform/gsm-l1/l1_sched.c#L369), [claim and release](../platform/gsm-l1/l1_tch.c#L153), [public declaration](../include/siegsm/port/l1hw.h#L276) and [FW89 implementation][xram]. |
| **FW89's `audio_route_call()` is handset-only and rejects S68.** | At FW89 `cd0e02c7` it selects fixed mono 8 kHz handset profiles for EL71/E71 and S75. Other boards return `-ENOTSUP`. Its stock S68 donor has the call script and the AFE mic circuit. SieGSM can therefore bring up a TCH without FW89 successfully opening S68 audio. The output callback only logs the return. Run the stock S68 route in the host, then verify call audio in both directions. See [host route selection][fw89-route], [output callback][fw89-audio] and [S68 board][s68-board]. |
| **The current call route has no input selection or mic mute control.** | In FW89 the call route uses the handset action. Its selector setup starts `AudioMute` at zero and the public call bridge exposes no input/mute operation. Stock call scripts have wired and Bluetooth branches and an uplink mute selector. Exercise mute, unmute and headset attach/detach on a connected call. Use independent tones at the handset and accessory inputs and check which one reaches the peer. During mute, verify local downlink audio and absence of the uplink tone at the peer. Verify route restoration when the accessory leaves. See [host selectors and call route][fw89-route] and [call-control API](../include/siegsm/l23/osmo_l23_call.h). |
| **The emulator fixture must match the selected ADC.** | Upstream `902ba35e62` has the handset input on `DSP:AFE_MIC1` for EL71, E71 and S68. It has no S75 microphone and these board definitions wire no second AFE input for a headset. The SieGSM paired `--microphones` runner uses the web fork's `PMB887X_MIC_FILE` backend. That fixture and the upstream driver's appended WAV input are distinct. Before judging S75 or headset silence, qualify the selected ADC and the needed input connection. See [emulator gap][emu-mic], [paired runner](../test/emu/gsmnet_pair.py#L303) and [tone generator and checks](../test/emu/gsmnet_audio.py). |
| **Physical gain, noise and voice-memo coexistence are open.** | The synthetic level result includes emulator gain, DSP processing and playback gain. Measure bias and capture gain on the actual board using a controlled source. Test start/stop, gain changes, hold/resume and loss of call, and confirm a clean idle route without dropping another audio user. For recorder or call-recording support, check codec quality, frame flags and buffer turnover, headset selection, and the DSP scratch overlap before enabling simultaneous users. See [DSP mask ROM and audio][recorder] and [S66 boot and DSP][s66-dsp]. |

A paired voice check needs both traffic channels and a network with an allowed codec. Compare
far-end audio against a different gated tone at each handset input. Verify actual capture
with the recorder before attributing silence to GSM. FR/EFR tests cover their configured
radio and host paths. HR, AMR, headset, SCO and a hardware microphone each need their own
acceptance evidence. See [existing GSM issues](gsm-issues.md#remaining-stock-features).

The FW89 C and Python script interpreters agreed across 628 request sequences on each of EL71,
E71, S75 and S68, including matching script-error outcomes. SieGSM's TCH, call-control and DTMF
host tests passed. The microphone verification above captures a stock voice-memo input, while
paired-network verification exercises a separate path.

[el71-board]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/board-el71.md
[e71-board]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/board-e71.md#display-keys-and-audio
[s68-board]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/board-s68.md#audio-schematic
[s75-board]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/board-s75.md#audio
[s66-dsp]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/sgold-s66-dsp.md
[s66-abort]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/emu-gaps/2026-12-18-s65-s66-stock-data-abort.md
[bluetooth]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/bluetooth-stock.md#voice-and-stereo-audio
[routes]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/audio-scripts.md
[l1-dsp]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/gsm-l1-dsp.md
[recorder]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/hw/dsp-audio-el71.md
[emu-mic]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/emu-gaps/2026-12-06-microphone-input-silent.md
[emu-afe]: https://github.com/Azq2/qemu-pmb887x/blob/f0a9edbadfea0f6456580d0b738cd531418be535/hw/arm/pmb887x/dsp/peripheral/afe.c
[emu-gsm]: https://github.com/siemens-mobile-hacks/FW89/blob/main/doc/research/emulator-gsm.md#3-stock-phones-on-the-osmocom-network
[fw89-route]: https://github.com/siemens-mobile-hacks/FW89/blob/main/platform/dsp/routing.c#L456
[fw89-audio]: https://github.com/siemens-mobile-hacks/FW89/blob/main/services/audiod/src/out_dsp.c#L142
[xram]: https://github.com/siemens-mobile-hacks/FW89/blob/main/platform/dsp/manager.c#L480
[s66-manual]: https://www.manualslib.com/manual/318772/Siemens-S66.html?page=93
[s65-mic]: https://firmware.center/firmware/Siemens/S65%20%28Penelope%29/Service%20Docs/S65_SP65_L25e_R1.1.pdf#page=36
[s68-manual]: https://i.smartphone.ua/docs/instr/instr_benq-siemens-s68_eng.pdf#page=31
[amr-file]: https://www.rfc-editor.org/rfc/rfc4867#section-5
