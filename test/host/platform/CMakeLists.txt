# SPDX-License-Identifier: MIT
# Layer 1's and the SIM driver's unit tests: production sources against fakes of the port
# (siegsm/port/*.h) in the tests themselves. A firmware's host tests may add this directory and
# set SIEGSM_TEST_SANITIZE (FW89: its sanitizer flags).
get_filename_component(siegsm_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(l1 "${siegsm_root}/platform/gsm-l1")
set(chip "${l1}/sgold2")
set(chip_tx "${chip}/l1_txpwr_cal.c" "${chip}/l1_radio.c")

set(SIEGSM_TEST_CHIP "${chip}")
function(siegsm_l1_test name)
	add_executable(${name} "${CMAKE_CURRENT_LIST_DIR}/${name}.c" ${ARGN})
	target_compile_features(${name} PRIVATE c_std_17)
	target_include_directories(${name} PRIVATE "${siegsm_root}/include" "${l1}" "${SIEGSM_TEST_CHIP}"
		"${siegsm_root}/platform/sim")
	# Each test fakes only what its sources reach: --gc-sections drops the rest.
	target_compile_options(${name} PRIVATE -g -O1 -Wall -Wextra -Werror -UNDEBUG
		-ffunction-sections -fdata-sections ${SIEGSM_TEST_SANITIZE})
	target_link_options(${name} PRIVATE -Wl,--gc-sections ${SIEGSM_TEST_SANITIZE})
	add_test(NAME platform.${name} COMMAND ${name})
endfunction()

siegsm_l1_test(test_l1_camp_tx "${l1}/l1_camp.c" "${l1}/l1_tch.c" "${l1}/l1_txpower.c"
	"${l1}/l1_txpwr.c" ${chip_tx} "${l1}/l1_level.c" "${l1}/l1_pktpwr.c" "${l1}/l1_timing.c" "${l1}/l1_ptcch.c")
siegsm_l1_test(test_l1_scan "${l1}/l1_sync.c" "${l1}/l1_fcch.c")
siegsm_l1_test(test_l1_windows "${l1}/l1_windows.c" "${chip}/l1_radio.c")
siegsm_l1_test(test_l1_fcch "${l1}/l1_fcch.c")
siegsm_l1_test(test_l1_search "${l1}/l1_sync.c" "${l1}/l1_fcch.c")
siegsm_l1_test(test_l1_pdch "${l1}/l1_dsp.c" "${chip}/l1_dsp_setup.c" "${l1}/l1_modu_cal.c")
siegsm_l1_test(test_l1_ptcch "${l1}/l1_ptcch.c")
siegsm_l1_test(test_l1_pdch_switch "${l1}/l1_pdch.c" "${l1}/l1_ptcch.c" "${l1}/l1_pktqual.c" "${l1}/l1_level.c")
siegsm_l1_test(test_l1_tch "${l1}/l1_tch.c" "${l1}/l1_sched.c" "${l1}/l1_txpower.c"
	"${l1}/l1_txpwr.c" ${chip_tx} "${l1}/l1_level.c" "${l1}/l1_pktpwr.c" "${l1}/l1_timing.c" "${l1}/l1_fcch.c"
	"${l1}/l1_handover.c" "${l1}/l1_ptcch.c")
siegsm_l1_test(test_l1_tx_orders "${l1}/l1_handover.c" "${l1}/l1_sched.c" "${l1}/l1_camp.c" "${l1}/l1_tch.c"
	"${l1}/l1_pdch.c" "${l1}/l1_timing.c" "${l1}/l1_txpwr.c" ${chip_tx} "${l1}/l1_level.c" "${l1}/l1_pktpwr.c"
	"${l1}/l1_pktqual.c" "${l1}/l1_fcch.c" "${l1}/l1_ptcch.c")
# The SGOLD's rests of the DSP too.
target_compile_definitions(test_l1_tx_orders PRIVATE L1_DSP_RESTS=1)
siegsm_l1_test(test_l1_handover "${l1}/l1_neighbour.c" "${l1}/l1_handover.c" "${l1}/l1_sched.c" "${l1}/l1_camp.c"
	"${l1}/l1_tch.c" "${l1}/l1_sync.c" "${l1}/l1_fcch.c" "${l1}/l1_timing.c" "${l1}/l1_level.c"
	"${l1}/l1_txpwr.c" ${chip_tx} "${l1}/l1_pktpwr.c" "${l1}/l1_ptcch.c")
siegsm_l1_test(test_l1_neighbour "${l1}/l1_neighbour.c" "${l1}/l1_handover.c" "${l1}/l1_sched.c" "${l1}/l1_camp.c"
	"${l1}/l1_tch.c" "${l1}/l1_sync.c" "${l1}/l1_fcch.c" "${l1}/l1_timing.c" "${l1}/l1_level.c"
	"${l1}/l1_txpwr.c" ${chip_tx} "${l1}/l1_pktpwr.c" "${l1}/l1_ptcch.c")
siegsm_l1_test(test_l1_neighbour_packet "${l1}/l1_neighbour.c" "${l1}/l1_pdch.c" "${l1}/l1_pktqual.c" "${l1}/l1_handover.c"
	"${l1}/l1_sched.c" "${l1}/l1_camp.c" "${l1}/l1_tch.c" "${l1}/l1_sync.c" "${l1}/l1_fcch.c" "${l1}/l1_timing.c"
	"${l1}/l1_level.c" "${l1}/l1_txpwr.c" ${chip_tx} "${l1}/l1_pktpwr.c" "${l1}/l1_ptcch.c")
siegsm_l1_test(test_l1_pktpwr "${l1}/l1_pktpwr.c" "${l1}/l1_txpwr.c" ${chip_tx})
siegsm_l1_test(test_l1_pktqual "${l1}/l1_pktqual.c")
siegsm_l1_test(test_l1_level "${l1}/l1_level.c")
siegsm_l1_test(test_l1_stop "${l1}/gsm_l1.c")
siegsm_l1_test(test_l1_cal_retry)
# The SGOLD's files have the names of the SGOLD2's.
set(SIEGSM_TEST_CHIP "${l1}/sgold")
siegsm_l1_test(test_l1_sgold_cal "${l1}/sgold/l1_agc_cal.c" "${l1}/sgold/l1_txpwr_cal.c" "${l1}/sgold/l1_afc_track.c"
	"${l1}/l1_agc_bands.c" "${l1}/l1_txpwr.c")
siegsm_l1_test(test_l1_sgold_radio "${l1}/sgold/l1_radio.c" "${l1}/sgold/l1_dsp_setup.c" "${l1}/l1_windows.c"
	"${l1}/l1_modu_cal.c")
siegsm_l1_test(test_l1_cal_retry_sgold)
siegsm_l1_test(test_l1_camp_tx_sgold "${l1}/l1_camp.c" "${l1}/l1_tch.c" "${l1}/l1_txpower.c" "${l1}/l1_txpwr.c"
	"${l1}/sgold/l1_txpwr_cal.c" "${l1}/sgold/l1_radio.c" "${l1}/l1_level.c" "${l1}/l1_pktpwr.c" "${l1}/l1_timing.c"
	"${l1}/l1_ptcch.c")
siegsm_l1_test(test_l1_neighbour_sgold "${l1}/l1_neighbour.c" "${l1}/l1_handover.c" "${l1}/l1_sched.c" "${l1}/l1_camp.c"
	"${l1}/l1_tch.c" "${l1}/l1_sync.c" "${l1}/l1_fcch.c" "${l1}/l1_timing.c" "${l1}/l1_level.c" "${l1}/l1_txpwr.c"
	"${l1}/sgold/l1_txpwr_cal.c" "${l1}/sgold/l1_radio.c" "${l1}/l1_pktpwr.c" "${l1}/l1_ptcch.c")
set(SIEGSM_TEST_CHIP "${chip}")
siegsm_l1_test(test_sim_pps "${siegsm_root}/platform/sim/pps.c")
siegsm_l1_test(test_sim_recovery "${siegsm_root}/platform/sim/card.c"
	"${siegsm_root}/platform/sim/pps.c" "${siegsm_root}/platform/sim/sim_info.c")
siegsm_l1_test(test_sim_chv "${siegsm_root}/platform/sim/sim_info.c")
siegsm_l1_test(test_sim_pin_replay "${siegsm_root}/platform/sim/card.c"
	"${siegsm_root}/platform/sim/pps.c" "${siegsm_root}/platform/sim/sim_info.c")
siegsm_l1_test(test_sim_info "${siegsm_root}/platform/sim/card.c"
	"${siegsm_root}/platform/sim/pps.c" "${siegsm_root}/platform/sim/sim_info.c")
siegsm_l1_test(test_stk "${siegsm_root}/src/stk.c" "${siegsm_root}/src/sms.c")
