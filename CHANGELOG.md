# Changelog

SieGSM's API (`include/siegsm/`) and port (`include/siegsm/port/`), as versioned by
`SIEGSM_API_VERSION` in `include/siegsm/siegsm.h`. See [doc/api.md](doc/api.md).

## 1.0.0 (unreleased)

First versioned API: SieGSM no longer depends on FW89 or NuttX.

- Layer 1 fills every uplink block of a signalling channel, and of a call's SACCH, that layer 2 has
  nothing for, as the stocks do.
- E-GSM channel 0 takes its own transmit power correction, the stocks' index 125, instead of index 0's.
- Added `siegsm/sim_info.h`: `sim_info()` tells what passed between the phone and the SIM card: its
  files, the PINs' tries, the line's failures and repairs, the status words. A firmware's build adds
  `platform/sim/sim_info.c` next to `card.c`. `osmo_l23_sim_look()` in `siegsm/l23/osmo_l23_sim.h`
  reads the card's files again for it.
- The log no longer has the SIM's ICCID and IMSI.
- `siegsm/l23/osmo_l23_call.h`: a second number can be dialled while the only call is held. New states
  `L23_CALL_DIALING_HELD` and `L23_CALL_ALERTING_HELD`; `L23_CALL_HELD` carries the cause when the second
  number wasn't reached.
- Added `siegsm/siegsm.h`: version macros, `siegsm_version()`, `struct siegsm_config` and
  `siegsm_init()`. The radio and PIN events are callbacks of the config, replacing the
  application-defined `siegsm_port_radio()` and `siegsm_port_pin_result()` of
  `siegsm/port.h`, which is removed.
- Added the port headers `siegsm/port/os.h`, `log.h`, `l1hw.h`, `simhw.h`, `net.h`. Layer 1 and
  the SIM driver reach the hardware and the OS only through them; a PDP context's DNS servers go
  through `siegsm_net_dns_server()`.
- Moved out: the TPU, RF, AFC and SIM register drivers (`hal/`) and their tests, the
  calibration tests against real dumps, the NuttX pieces of the Osmocom port (TUN, DNS, getopt,
  `config.h`, header shims). A firmware provides them (`SIEGSM_OSMO_PORT_DIR`).
- The in-process glue moved from `third_party/osmocom/port/nuttx` to `port/inproc`;
  `osmo_port.c` is `osmo_stubs.c`. Patches and talloc key on `SIEGSM_INPROC`, not `__NuttX__`.
- Moved `platform/include/platform/gsm_l1.h` and `sim.h` to `siegsm/gsm_l1.h` and `siegsm/sim.h`,
  and the in-process stack's headers to `siegsm/l23/`.
- Build: `OSMO_PORT=inproc` (was `nuttx`). Flags `SIEGSM_DEBUG` and `SIEGSM_RECEIVE_ONLY` (were
  `FW89_DEBUG` and `FW89_RAMBOOT`).
- `osmo_mem_set_heap()` replaces `osmo_mem_test_hooks()` (kept as an alias).
- `l1hw.h`: added `l1hw_rf_chip()` (HD155153NP or Bright 6PLA; layer 1 times the transmit
  window by it), `l1hw_rf_end()` and `l1hw_rf_transmit_end()`; `struct l1hw_rf_init_telegram`
  has a `gap`; `L1HW_RF_INIT_TELEGRAMS` is 19.
- The Bright 6PLA's crystal sub-range the E71 stock's way: added `l1hw_rf_subrange_set()` (R7 of
  the next init telegrams), `gsm_l1_subrange()` and `gsm_l1_subrange_name()`; the AFC's
  correction takes the (sub-range − calibrated) × step offset, and the camp's watch moves the
  sub-range for the next radio start (EELITE 307, EEFULL 5436, read only). Layer 1 works out the
  AFC start value after `l1hw_rf_board_init()`, inside `l1_sched_start()`. New lines
  `telephony: l1 subrange …` and, in debug builds, `telephony: dm est|rel …`.
- A sub-range move is saved into EEFULL 5436 +0x12 as the stock saves it: added
  `l1hw_cal_eefull_write()` (called from `gsm_l1_work()`, a thread),
  `gsm_l1_subrange_step()` (a move for tests), and `saved`, `saves`, `save_err` in
  `struct gsm_l1_subrange_info`. New lines `telephony: l1 subrange saved …` and `… save of …
  failed`; the subrange line ends with `saved=<n>`.
- Transmit is on by default in every build: `SIEGSM_RECEIVE_ONLY` is no longer set by FW89's
  RAM boot (it remains an opt-in flag).
- Added the POSIX reference port `port/host` (`os.h`, `log.h`, `net.h`). Tests: layer 1's unit
  tests and the hopping test run in the standalone build;
  `tools/check_independent.sh` checks the independence.
- Idle-mode DRX for the firmware's deep sleep : `gsm_l1_sleep_frames()` (the frames
  until layer 1's next event: the own paging block, its extended one in extended paging, the
  BCCH when due), `gsm_l1_slept()` (the frame number moved on by the frames slept) and
  `gsm_l1_sleep_info()`; `l1hw_sleep_client()` registers them with the port at the radio's
  start and NULLs at its stop. Layer 1 reads only those blocks while camped with a paging plan,
  follows the page mode of its own block, and after a sleep publishes an empty window and the
  RF initialisation before the block, as the stock.
- The paging plan (`struct osmo_l1ctl_paging`) gains `block` and `extended` (CCCH block numbers
  over the paging period), stands with AGCH-reserved blocks (BS_AG_BLKS_RES ≠ 0) and in limited
  service (no location updating), and `struct gsm_l1_cbch_req` carries `paging_block` and
  `paging_extended`.
- `siegsm_sms_decode()` decodes every well-formed payload: surrogate pairs to UTF-8, unpaired
  ones to U+FFFD, unknown extension codes by the default table, 8-bit data as dots and ASCII.
  Added `siegsm_sms_coding()`. The USSD, cell broadcast and SIM Toolkit texts decode the same way.
- Added `l1_radio_off(detach_ms)`: the radio off with less than the 5 s for the network's answer to
  the detach, for a battery that is nearly empty. It returns within detach_ms + 2 s.
- Added `osmo_l23_sms_memory_available()`: RP-SMMA after a message was refused for lack of memory.
- PIN attempts come from the card (SELECT, STATUS), not from a count of three: added
  `l1_pin_tries()` and `SIEGSM_PIN_ERROR`; `pin_result` gives 0 tries when they are unknown.
- SIM Toolkit menus read all three UCS-2 label codings of TS 11.11 annex B, and one unreadable
  label no longer costs the menu.
- The AFC tracks the network's frequency as the stock does, and its learning is saved into EEFULL
  5439 +0x34 through `l1hw_cal_eefull_write()`.
- PCS 1900 transmits through the high bands' window group, as the stock does.
- The packet channel has a timing advance and a power level of its own: added
  `GSM_L1_PDCH_PARAM_REQ` and `osmo_l1ctl_inproc_pdch_param()`. Its bursts follow the advance of the
  assignment and of the PACCH messages (`rlcmac-packet-timing.patch`) and are left out while there
  is none. New line `telephony: gprs ta <n> pcl <n>`.
- The PACKET CONTROL ACKNOWLEDGEMENT goes out as four access bursts where the cell or the poll asks
  for them, and the POLLING bit and PACKET POLLING REQUEST are answered (`rlcmac-control-ack.patch`).
  `GSM_L1_PDCH_UL_REQ` takes blocks of one or two octets for them (`GSM_L1_PDCH_ACCESS_MAX`).
- A final PACKET UPLINK ACK/NACK that offered a new TBF while data waited could stop the program:
  RLC/MAC asserted that its poll came with this phone's USF. A downlink TBF with a starting time now
  starts on every timeslot, not on 0 alone.
- The packet uplink's power follows alpha and gamma (`rlcmac-power-control.patch`): added
  `struct gsm_l1_pdch_power` to `pdch_param` and `osmo_l1ctl_inproc_packet_power()`. New line
  `telephony: gprs alpha <n>`.
- With the gain calibration a call's RXLEV comes from its received bursts, full and subset apart
  (`gsm_l1_tch_rxlev()`), and its neighbours are measured at their own gain. The serving cell's
  monitors count in its gain, as in the stock.
- An IMMEDIATE ASSIGNMENT for packet service whose mobile allocation names no channel is ignored.
- A packet access without an answer is tried again after 13 s, one that is rejected after the wait
  indication; queued uplink data waited for a downlink assignment before. An access is Max retrans +
  1 requests spaced by the cell's Tx-integer. A lost answer to a new TBF asked for in the final
  acknowledgement no longer keeps the phone on the packet channel, and the retry after T3164, T3166
  or N3104_MAX sends its blocks again. An uplink TBF asked for in a PACKET DOWNLINK ACK/NACK no longer
  waits out T3168 when the downlink TBF ends without an answer (`rlcmac-access-retry.patch`).
- Malformed or untimely PACKET UPLINK ASSIGNMENT and ACK/NACK messages and an endless downlink LLC
  frame no longer stop the program; another mobile's timing advance and power are not taken
  (`rlcmac-invalid-messages.patch`).
- The uplink LLC queue keeps its delay limit and its order after a TBF (`rlcmac-llc-queue.patch`).
- Packet service follows TS 24.008 and the stock's pauses. A refused attach was repeated at once and
  without end; an attach, routing area update or PDP context that fails is tried again after T3311,
  T3302 or a growing pause, and after a refusal not before the SIM, the network or the area changes
  (`port/inproc/l23_gprs_retry.c`). `struct l23_state` says `L23_GMM_IDLE` during the pauses.
- A detach or PDP context deactivation by the network is answered and takes the interface down; a
  detach did not before, and LLC stayed suspended after a failed routing area update
  (`gmm-procedures.patch`, `sm-procedures.patch`, `common-apn-fsm.patch`).
- Session management requests carry the transaction identifier flag 0, as the stock's; the P-TMSI
  signature and the LLC SAPI the network chose are used; an XID command is answered as a response.
- LLC, SNDCP, GMM and SM messages that make no sense no longer stop the program
  (`llc-peer-frames.patch`, `sndcp-peer-frames.patch`).
- `osmo_l23_cell()` returns the copy layer23's thread made after its last turn
  (`osmo_l23_cell_update()`) and may be called from any thread.
- DNS servers are read from an IPCP Configure-Ack or -Nak whatever its identifier.
- An uplink block queued after its first frame waits for the channel's next block.
- A DISCONNECT with progress indicator 8 keeps the call `L23_CALL_ACTIVE` with its cause while the
  network plays its announcement; `osmo_l23_call_hangup()` sends the RELEASE. The late RELEASE
  COMPLETE of an ended call no longer ends a call dialled after it.
- Only a card without a readable IMSI is refused; EF-ICCID, EF-LOCI and EF-LOCIGPRS may be missing.
- `siegsm_ussd_decode()` reads every GSM and UCS-2 coding of TS 23.038 section 5: added
  `siegsm_cbs_coding()`.
- SIM Toolkit: commands that come before the menu or the text asked for are refused one by one, up to
  8, instead of ending the request. The menu's commands no longer cut in between a 9F xx and layer23's
  GET RESPONSE (`sim_apdu()` may return -EBUSY for them).
- Added `osmo_l23_sim_unblock()` (PUK and new PIN), the config's `puk_result` callback and
  `l1_puk_tries()`. After an unblock the SIM driver's recovery verifies the new PIN. PINs and PUKs
  are no longer logged.
- Added `siegsm/l23/osmo_l23_time.h` and the config's `network_time` callback: the time, zone and
  daylight saving of MM INFORMATION and GMM INFORMATION.
- A PIN or PUK the card did not answer, or answered without a verdict, no longer blocks every later
  entry: `pin_result` and `puk_result` report `SIEGSM_PIN_ERROR` with the tries read again, or
  `SIEGSM_PIN_BLOCKED`. The replay of an accepted PIN after a card reset needs the same EF-ICCID and
  all three tries, and ends with the first PIN command that is refused or not answered; added
  `sim_take_pin_lost()` and `osmo_l23_sim_pin_lost()`.
- Added `osmo_l23_sim_code()` with the `code_result` callback (change the PIN, ask for it at the start
  or not, change PIN2, unblock PIN2), `l1_pin2_tries()`, `l1_puk2_tries()` and `l1_pin_on()`. After a
  reset of the card the PIN sent again is the changed one.
- Fixed dialling: a SIM with EF-ADN invalidated lets the phone reach only the numbers of its EF-FDN.
  Added `siegsm/l23/osmo_l23_fdn.h` (`osmo_l23_fdn_check()`, `osmo_l23_fdn_state()`);
  `osmo_l23_call_dial()`, `osmo_l23_sms_send()` and `osmo_l23_ussd_send()` return its -EACCES and
  -EAGAIN. Such a card registers: its EF-IMSI and EF-LOCI are rehabilitated when they are read or
  written.
- Sending messages: a relative validity period (`struct siegsm_sms_data` has `validity`,
  `osmo_l23_sms_validity()` the SIM's); a failed one is sent up to twice more with TP-RD, unless the
  cause is final; the parts of a long one keep the connection; `osmo_l23_sms_last_reference()` is
  EF-SMSS's TP-MR, which each new one updates. A message that got no answer ends with cause 41, no
  longer 21.
- The IMEISV is the IMEI's first 14 digits and two of the firmware's version, which
  `osmo_l1ctl_inproc_set_software_version()` sets.
- Added `siegsm/l23/osmo_l23_waiting.h`: the SIM's mailbox indications (EF-MWIS, CPHS), read with the
  card and kept there.
- A HOLD, RETRIEVE or key tone without an answer is given up after 10 s, a join after 7 s.
- USSD that the network starts: notifications are confirmed, requests answered (`L23_USSD_NETWORK` in
  the session's ID), anything else refused as TS 24.080 asks. Replies take any text of the GSM
  alphabet: `siegsm_ussd_encode()`.
- `osmo_l23_status()`'s operator comes from the SIM first (SPN, PNN with OPL, CPHS), then from the
  network, each name kept for its own network and UCS-2 decoded, then from the built-in table.
- SIM Toolkit runs from the card's start on: `siegsm_stk_run()`, called for the new callback
  `toolkit` of `siegsm_config`, sends the profile, does the card's commands and gives it its messages
  (SMS-PP data download); the application gets the menu, texts and poll interval through
  `struct siegsm_stk_app`. `siegsm_menu_load()` is gone, and `siegsm_menu_select()` and
  `siegsm_menu_done()` take that struct. New in the SIM driver: `sim_proactive()`,
  `sim_take_proactive()`, `sim_activations()`; `sim_apdu()` fetches an ENVELOPE's response itself.
- `sim_clock_poll()` stops the card's clock half a second after the last command, if the card allows it
  and at the level it allows. The host calls it from its loop and implements `simhw_clock_stop()` and
  `simhw_clock_start()` in `port/simhw.h`.
- A SIM file that can't be read no longer stops the ones after it, and only what failed is read again.
  A card that doesn't tell whether fixed dialling is on allows calls, as the stock firmware does.
- Added `osmo_l23_fdn_switch()`, `osmo_l23_fdn_write()`, `osmo_l23_fdn_count()` and
  `osmo_l23_fdn_get()`: fixed dialling is switched and its list read and edited with PIN2;
  `code_result` tells the end with `L23_SIM_FDN_ON`, `L23_SIM_FDN_OFF` and `L23_SIM_FDN_WRITE`.
- `struct l23_status` has the network's whole name (`name`, 24 characters) and the SIM's service
  provider for a second line (`provider`).
- `l1hw.h`: added `l1hw_rf_board_power()`, the receiver's supply between two paging blocks and two
  searches; a port that returns false keeps it on. Added `l1hw_dsp_idle_ok()`: false while anyone but
  layer 1 uses the DSP. `struct gsm_l1_sleep_info` has `rounds`, `rf_off`
  and `rf_off_frames`.
- `gsm_l1_sleep_frames()` also gives frames while layer 1 has no job (no cell, no SIM): the receiver and
  the DSP are off then, and the transceiver is initialised again before the next request. The pause
  between two searches without a cell is the stock's 30 s (was 20 s).
- The search for a cell cuts its frames as the stock does: never one shorter than 2500 ticks, and in step
  with the cell only after a good SCH. Before, one bad SCH made all later tries of that search fail too.
- The radio switched on again between two searches without a cell searches at once. Before, it waited
  another pause, and after the user's search for networks it never searched again.
- The stack's timers no longer follow the clock. Set back by an hour, it held all of them up for an hour,
  the next search for a cell included; set forward, it ended them all.
- The phone asks for the end of a PDP context up to five times, 8 s apart, until the network answers.
- The network may change a running PDP context (MODIFY PDP CONTEXT REQUEST): SAPI, quality, address.
- The packet channel's quality reports carry the level, its variance, the bit errors and the interference
  measured (`gsm_l1_pdch_quality()`); the `num_biterr` of a PDCH_DL_IND is `uint16_t`.
- Two packet accesses in a row without an answer make the phone leave the cell.
- A circuit-switched connection of the phone's own ends the packet channel at once and suspends the packet
  service (GPRS SUSPENSION REQUEST); a routing area update resumes it when the network did not.
- The phone tells the packet network where it is: routing area and cell updates, combined attach,
  update and detach in network mode of operation I. The packet identity and key are kept on the SIM
  (EF-LOCIGPRS, EF-KcGPRS). A routing area update that fails leaves the phone registered.
- Added `siegsm/l23/osmo_l23_apn.h`: the access point with user and password (PAP), set at run time in
  place of the configuration's name.
- Added `siegsm/l23/osmo_l23_network.h`: a search for networks, a choice from its list, and back to the
  automatic choice; a search or a choice that fails goes back to the network from before.
- A packet transfer is left for a better cell or when the serving one is lost
  (`mobile-transfer-reselection.patch`, `rlcmac-network-order.patch`): layer 1 measures the neighbours on
  the packet channel, and `GSM_L1_NEIGH_PM_IND` has the serving cell's level there too.
- The continuous timing advance of a packet channel (PTCCH): `pdch_param.ptcch` of a PDCH_PARAM_REQ, counted
  in `ptcch_tx` and `ptcch_ta` of `gsm_l1_pdch_trace()`.
- Handover to another cell: `GSM_L1_HANDOVER_REQ` and `GSM_L1_HANDOVER_IND` in `gsm_l1.h`. The in-process
  transport passes the steps with `osmo_l1ctl_handover()` and the sink of
  `osmo_l1ctl_inproc_set_handover_sink()`.
- Neighbours' BSICs during a call or a packet transfer: `GSM_L1_NEIGH_ID_IND` in `gsm_l1.h`. On a traffic
  or packet channel layer 1 searches the cells of `GSM_L1_NEIGH_PM_REQ` in the idle frames without being
  asked. A transfer isn't left for a neighbour that sends another BSIC than the one its system information was
  read with (`mobile-transfer-bsic.patch`). `telephony: pdch end` ends with `neighbours=<read>/<searches>`.
- Calls whose radio link fails are re-established (TS 24.008, 4.5.1.6). Added `L23_CALL_LOST` to
  `enum l23_call_state`: the state from the failure until the call goes on or ends. New lines
  `telephony: call lost its radio link` and `telephony: call re-established`.
- `gsm_l1.h`: a packet channel's order for a starting time (`pdch_req.start_fn`) leaves the channel as it is until
  that frame. `pdch_req` has `changes` and `change_fn` for an order that is repeated until a change that was given
  before; `pdch_param` is `struct gsm_l1_pdch_param` and has `starts` and `start_fn` for values that hold from an
  assignment's start on.
- `l23/osmo_l1ctl_inproc.h`: added `osmo_l1ctl_inproc_packet_param_start()` and
  `osmo_l1ctl_inproc_packet_assignment()`, the starting frame, the carriers and the timeslots of an assignment
  during a packet transfer.
- Frequency hopping with ARFCN 0 in a mobile allocation: it is the first carrier of the sequence, not the last, for
  calls and signalling channels (`mobile-hopping-order.patch`) and for packet channels.
- N3102 (TS 44.060 9.3.3.2): a cell that loses the uplink's acknowledgements too often, by its own `PAN_DEC`,
  `PAN_INC` and `PAN_MAX`, is left for another one (`rlcmac-n3102.patch`).
- A PACKET DOWNLINK ASSIGNMENT with CONTROL_ACK 0 after the last block moves the finished TBF, which answers with its
  final acknowledgement again, instead of starting a new one (`rlcmac-finished-downlink.patch`).
- GSM off in a connection on a cell without IMSI attachment ends the connection and the SIM's session at once
  (`mobile-detach-connection.patch`).
- The way back from a search or a choice of a network, and to the automatic choice, waits for the end of a call.
- Added `siegsm/l23/osmo_l23_channels.h`: the channels of the networks used last, for the application to
  save. Layer23 reads them at the start from its `.ba` file.
- Added `osmo_l23_sim_refresh()`; SIM Toolkit's REFRESH of kinds 0 to 3 reads the card again.
- A call that was hung up is `L23_CALL_ENDED` at once, and the next number can be dialled while the network
  clears the old one. Requests during a location update wait for its end. MODIFY is refused with a
  message, so that the call can still be held.
- `osmo_l23_sms_callbacks`: only `-ENOSPC` is answered as a full memory (22), any other error with 111.
- USSD: 60 s for every answer. A network of phase 1 gets the request in its own form.
- Areas that refused packet data are tried again after 12 hours, networks after 24.
- The SIM's list of forbidden networks is not written when it could not be read. An IMSI shorter than its
  file is accepted. The key and its number change together, after the card's answer.
- `l1hw_cal_eelite()` and `l1hw_cal_eefull()` may return `-EAGAIN` for a block that can't be looked for now. Layer 1
  then uses its defaults and looks again at the next radio start or search.
- A PDP context's answer gives `siegsm_net_dns_server()` one server, the first that isn't 0.0.0.0.
- The times of cells, searches and refused location areas don't move when the clock is set
  (`mobile-cell-times.patch`).
- An uplink assignment for EGPRS in answer to a packet access is no answer: the phone stays on the CCCH and the
  access goes on (`rlcmac-egprs-assignment.patch`).
- An ICCID file longer than ten bytes gives its first 20 digits (`mobile-iccid-length.patch`).
