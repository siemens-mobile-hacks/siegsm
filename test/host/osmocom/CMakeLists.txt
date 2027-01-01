# SPDX-License-Identifier: MIT
#
# The Osmocom stack as FW89 patches it (third_party/osmocom/patches).
get_filename_component(siegsm_inc "${CMAKE_CURRENT_LIST_DIR}/../../../include" ABSOLUTE)
add_test(NAME osmocom.ms_capability COMMAND "${FW89_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/test_ms_capability.py")

# RLC/MAC itself, built for the host from the fetched sources (tools/telephony/fetch_osmocom.py)
# with FW89's patches; without the sources the test is not made.
if(NOT TARGET osmo_gprs_rlcmac AND EXISTS "${FW89_OSMOCOM_SRC}/libosmo-gprs/src/rlcmac/rlcmac.c")
	enable_language(C)
	set(OSMO_PORT linux)
	add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../../third_party/osmocom" osmocom EXCLUDE_FROM_ALL)
endif()
if(TARGET osmo_gprs_gmm)
	get_target_property(gmm_src osmo_gprs_gmm GMM_PDU_SRC)
	add_executable(test_gmm_capability test_gmm_capability.c)
	add_dependencies(test_gmm_capability osmo_gprs_gmm)
	get_target_property(gmm_inc osmo_gprs_gmm INCLUDE_DIRECTORIES)
	target_include_directories(test_gmm_capability BEFORE PRIVATE ${gmm_inc})
	target_include_directories(test_gmm_capability PRIVATE "${gmm_src}" "${siegsm_inc}"
		"${CMAKE_CURRENT_LIST_DIR}/../../../third_party/osmocom/port/inproc"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include" "${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_gmm_capability PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_gmm_capability PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_gmm_capability PRIVATE osmo_gprs_gmm osmo_flags)
	add_test(NAME osmocom.gmm_capability COMMAND test_gmm_capability)
endif()

if(TARGET osmo_gprs_rlcmac)
	add_executable(test_rlcmac_dl_ass_access rlcmac_dl_ass_access.c)
	target_link_libraries(test_rlcmac_dl_ass_access PRIVATE osmo_gprs_rlcmac osmo_flags)
	add_test(NAME osmocom.rlcmac_page_poll COMMAND test_rlcmac_dl_ass_access poll)
	add_test(NAME osmocom.rlcmac_page_watchdog COMMAND test_rlcmac_dl_ass_access watchdog)
	add_test(NAME osmocom.rlcmac_circuit_page COMMAND test_rlcmac_dl_ass_access page)
	add_test(NAME osmocom.rlcmac_sba_same COMMAND test_rlcmac_dl_ass_access same)
	add_test(NAME osmocom.rlcmac_sba_past COMMAND test_rlcmac_dl_ass_access past)
	add_test(NAME osmocom.rlcmac_sba_late COMMAND test_rlcmac_dl_ass_access late)
	add_test(NAME osmocom.rlcmac_sba_exact COMMAND test_rlcmac_dl_ass_access exact)
	add_test(NAME osmocom.rlcmac_sba_cycle COMMAND test_rlcmac_dl_ass_access cycle)
	add_test(NAME osmocom.rlcmac_sba_wrap COMMAND test_rlcmac_dl_ass_access wrap)
	add_test(NAME osmocom.rlcmac_sba_boundary COMMAND test_rlcmac_dl_ass_access boundary)
	add_test(NAME osmocom.rlcmac_foreign COMMAND test_rlcmac_dl_ass_access foreign)
	add_test(NAME osmocom.rlcmac_foreign_only COMMAND test_rlcmac_dl_ass_access foreign-only)
	add_test(NAME osmocom.rlcmac_dl_ass_access COMMAND test_rlcmac_dl_ass_access)
	add_executable(test_packet_ta test_packet_ta.c)
	target_link_libraries(test_packet_ta PRIVATE osmo_gprs_rlcmac osmo_flags)
	target_compile_options(test_packet_ta PRIVATE -UNDEBUG)
	foreach(mode valid invalid uplink)
		add_test(NAME osmocom.packet_ta_${mode} COMMAND test_packet_ta ${mode})
	endforeach()
	add_executable(test_packet_ack test_packet_ack.c)
	target_link_libraries(test_packet_ack PRIVATE osmo_gprs_rlcmac osmo_flags)
	target_compile_options(test_packet_ack PRIVATE -UNDEBUG)
	foreach(control_ack_type 0 1)
		foreach(access_burst_type 0 1)
			foreach(assignment poll late none uplink)
				add_test(NAME osmocom.packet_ack_${control_ack_type}${access_burst_type}_${assignment}
					COMMAND test_packet_ack ${control_ack_type} ${access_burst_type} ${assignment})
			endforeach()
		endforeach()
	endforeach()
	add_test(NAME osmocom.packet_quality COMMAND test_packet_ack 1 0 quality)
	# It reads RLC/MAC's structures: the patched headers first, as osmo_gprs_rlcmac sees them.
	get_target_property(rlcmac_inc osmo_gprs_rlcmac INCLUDE_DIRECTORIES)
	add_executable(test_packet_retry test_packet_retry.c)
	target_include_directories(test_packet_retry BEFORE PRIVATE ${rlcmac_inc})
	target_link_libraries(test_packet_retry PRIVATE osmo_gprs_rlcmac osmo_flags)
	target_compile_options(test_packet_retry PRIVATE -UNDEBUG)
	foreach(mode unanswered window reassigned tbf_est t3164 both_directions downlink_gone downlink_answered t3166 n3104 four_times
			other_tlli no_slot early_ack endless other_tfi codel countdown_queue order leave)
		add_test(NAME osmocom.packet_retry_${mode} COMMAND test_packet_retry ${mode})
	endforeach()
	add_executable(test_packet_order test_packet_order.c)
	target_include_directories(test_packet_order BEFORE PRIVATE ${rlcmac_inc})
	target_link_libraries(test_packet_order PRIVATE osmo_gprs_rlcmac osmo_flags)
	target_compile_options(test_packet_order PRIVATE -UNDEBUG)
	foreach(mode index_downlink_ends index_uplink_ends index_new_uplink index_both_end index_downlink_again
			release_uplink release_uplink_polled release_poll_lost release_uplink_of_both release_downlink
			release_downlink_alone release_uplink_normal release_uplink_at_once release_others slot_released slot_kept
			window_lost window_acknowledged window_lost_both
			n3102_cell_lost n3102_recovers n3102_new_cell n3102_off n3102_not_sent
			reject_request reject_without_wait reject_new_cell reject_in_downlink reject_others
			uplink_moves uplink_new_usf uplink_starts_later uplink_polls_left uplink_finishing uplink_keeps_rest
			uplink_twice uplink_refused uplink_other_slot uplink_others request_answered request_refused
			downlink_keeps_window downlink_moves downlink_successor downlink_refused downlink_finished
			downlink_finished_silence downlink_without_tfi
			index_waits index_waited_for released_before_start
			reconfigure_moves reconfigure_usf reconfigure_request reconfigure_new_downlink
			reconfigure_no_downlink_slot reconfigure_no_downlink_tfi reconfigure_no_uplink_slot
			reconfigure_unusable reconfigure_others)
		add_test(NAME osmocom.packet_order_${mode} COMMAND test_packet_order ${mode})
	endforeach()
endif()

if(TARGET l23_common)
	add_executable(test_plmn_bcd test_plmn_bcd.c)
	target_compile_options(test_plmn_bcd PRIVATE -UNDEBUG)
	target_link_libraries(test_plmn_bcd PRIVATE osmo_gsm osmo_flags)
	add_test(NAME osmocom.plmn_bcd COMMAND test_plmn_bcd)
	add_executable(test_cbch test_cbch.c ../../../src/cbch.c ../../../src/sms.c)
	target_include_directories(test_cbch PRIVATE ../../../include ../../../src)
	target_compile_options(test_cbch PRIVATE -Wall -Wextra -Wpedantic -Werror
		-fsanitize=address,undefined -fno-sanitize-recover=all)
	target_link_options(test_cbch PRIVATE -fsanitize=address,undefined)
	target_link_libraries(test_cbch PRIVATE pthread)
	add_test(NAME osmocom.cbch COMMAND test_cbch)
	set(inproc "${CMAKE_CURRENT_LIST_DIR}/../../../third_party/osmocom/port/inproc")
	add_executable(test_packet_usf test_packet_usf.c "${inproc}/l1ctl_inproc.c")
	target_include_directories(test_packet_usf PRIVATE "${siegsm_inc}" ../../../include
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include" "${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_packet_usf PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_packet_usf PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_packet_usf PRIVATE osmo_flags osmo_gsm pthread)
	add_test(NAME osmocom.packet_usf COMMAND test_packet_usf)
	add_executable(test_l1_bridge test_l1_bridge.c)
	target_include_directories(test_l1_bridge PRIVATE "${siegsm_inc}" ../../../include
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include" "${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_l1_bridge PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_l1_bridge PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_l1_bridge PRIVATE osmo_flags osmo_gsm pthread)
	add_test(NAME osmocom.l1_bridge COMMAND test_l1_bridge)
	add_executable(test_l1_restart test_l1_restart.c)
	target_include_directories(test_l1_restart PRIVATE "${siegsm_inc}" ../../../include
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include" "${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_l1_restart PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_l1_restart PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_l1_restart PRIVATE osmo_flags osmo_gsm pthread)
	add_test(NAME osmocom.l1_restart COMMAND test_l1_restart)
	# Allocation failures (patches/rlcmac-alloc-fail.patch, llc-alloc-fail.patch): RLC/MAC's
	# patched headers first, as osmo_gprs_rlcmac sees them.
	get_target_property(rlcmac_inc osmo_gprs_rlcmac INCLUDE_DIRECTORIES)
	add_executable(test_gprs_alloc_fail test_gprs_alloc_fail.c)
	target_include_directories(test_gprs_alloc_fail BEFORE PRIVATE ${rlcmac_inc})
	target_link_libraries(test_gprs_alloc_fail PRIVATE osmo_gprs_rlcmac osmo_gprs_llc osmo_flags)
	target_compile_options(test_gprs_alloc_fail PRIVATE -UNDEBUG)
	foreach(mode ul-tbf dl-tbf ctrl-block llc)
		add_test(NAME osmocom.alloc_fail_${mode} COMMAND test_gprs_alloc_fail ${mode})
	endforeach()
	# The stack's reserve (port/osmo_mem.c, in osmo_talloc).
	add_executable(test_osmo_mem test_osmo_mem.c)
	target_link_libraries(test_osmo_mem PRIVATE osmo_talloc)
	target_compile_options(test_osmo_mem PRIVATE -UNDEBUG)
	add_test(NAME osmocom.osmo_mem COMMAND test_osmo_mem)
	add_executable(test_packet_access test_packet_access.c)
	target_include_directories(test_packet_access PRIVATE "${inproc}"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include")
	target_link_libraries(test_packet_access PRIVATE osmo_gprs_rlcmac osmo_flags)
	target_compile_options(test_packet_access PRIVATE -UNDEBUG)
	add_test(NAME osmocom.packet_access COMMAND test_packet_access)
	add_executable(test_packet_page test_packet_page.c)
	target_include_directories(test_packet_page PRIVATE "${inproc}"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include")
	target_link_libraries(test_packet_page PRIVATE osmo_gprs_rlcmac osmo_flags)
	target_compile_options(test_packet_page PRIVATE -UNDEBUG)
	add_test(NAME osmocom.packet_page COMMAND test_packet_page)
	add_executable(test_rxqual test_rxqual.c)
	target_include_directories(test_rxqual PRIVATE "${siegsm_inc}")
	target_compile_options(test_rxqual PRIVATE -UNDEBUG)
	add_test(NAME osmocom.rxqual COMMAND test_rxqual)
	add_executable(test_l23_detach test_l23_detach.c "${inproc}/l23_sim.c")
	target_include_directories(test_l23_detach PRIVATE "${siegsm_inc}"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include")
	target_link_libraries(test_l23_detach PRIVATE osmo_flags pthread)
	add_test(NAME osmocom.detach COMMAND test_l23_detach)
	# The PIN's whole way down to the card's line; sim.c as fetched, the phone's patch is about SMS.
	set(sim_platform "${CMAKE_CURRENT_LIST_DIR}/../../../platform")
	get_target_property(plmn_src l23_common PLMN_SRC)
	add_executable(test_sim_pin test_sim_pin.c test_sim_pin_l1.c "${inproc}/l23_sim.c"
		"${inproc}/l23_fdn.c" "${inproc}/l23_fdn_edit.c" "${inproc}/l23_look.c"
		"${CMAKE_CURRENT_LIST_DIR}/../../../src/sms.c"
		"${plmn_src}/networks.c" "${sim_platform}/gsm-l1/gsm_l1.c" "${sim_platform}/sim/card.c"
		"${sim_platform}/sim/pps.c" "${sim_platform}/sim/sim_info.c")
	add_dependencies(test_sim_pin l23_common)
	set_source_files_properties("${plmn_src}/networks.c" PROPERTIES GENERATED TRUE)
	target_include_directories(test_sim_pin PRIVATE "${siegsm_inc}" "${inproc}" "${sim_platform}/gsm-l1"
		"${sim_platform}/gsm-l1/sgold2"
		"${sim_platform}/sim" "${plmn_src}" "${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/src/common"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include" "${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_sim_pin PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	# Layer 1's radio is not there: only its SIM requests are made.
	target_link_options(test_sim_pin PRIVATE -Wl,--gc-sections -Wl,--unresolved-symbols=ignore-all)
	target_link_libraries(test_sim_pin PRIVATE osmo_gsm osmo_flags pthread m)
	add_test(NAME osmocom.sim_pin COMMAND test_sim_pin)
	# The files beyond subscriber.c's list, with the phone's sim.c, on a card of files.
	set(files_dir "${CMAKE_CURRENT_BINARY_DIR}/gen/patched-sim")
	set(files_src src/host/layer23/src/common)
	set(files_patches "${CMAKE_CURRENT_LIST_DIR}/../../../third_party/osmocom/patches/sim-sms-count.patch"
		"${CMAKE_CURRENT_LIST_DIR}/../../../third_party/osmocom/patches/sim-files.patch")
	add_custom_command(OUTPUT "${files_dir}/${files_src}/sim.c"
		COMMAND ${CMAKE_COMMAND} -E remove_directory "${files_dir}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${files_dir}/${files_src}"
		COMMAND ${CMAKE_COMMAND} -E copy "${FW89_OSMOCOM_SRC}/osmocom-bb/${files_src}/sim.c" "${files_dir}/${files_src}"
		COMMAND ${CMAKE_COMMAND} -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
			git -C "${files_dir}" apply -p2 ${files_patches}
		DEPENDS "${FW89_OSMOCOM_SRC}/osmocom-bb/${files_src}/sim.c" ${files_patches} VERBATIM)
	add_executable(test_sim_files test_sim_files.c "${files_dir}/${files_src}/sim.c"
		"${inproc}/l23_files.c" "${inproc}/l23_fdn.c" "${inproc}/l23_fdn_edit.c"
		"${inproc}/l23_look.c" "${sim_platform}/sim/sim_info.c"
		"${inproc}/l23_waiting.c" "${inproc}/l23_names.c" "${CMAKE_CURRENT_LIST_DIR}/../../../src/sms.c" "${plmn_src}/networks.c")
	add_dependencies(test_sim_files l23_common)
	target_include_directories(test_sim_files PRIVATE "${siegsm_inc}" "${inproc}" "${plmn_src}"
		"${sim_platform}/sim"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/${files_src}"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include" "${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_sim_files PRIVATE -ffunction-sections -fdata-sections -UNDEBUG
		-fsanitize=address,undefined -fno-sanitize-recover=all)
	target_link_options(test_sim_files PRIVATE -Wl,--gc-sections -fsanitize=address,undefined)
	target_link_libraries(test_sim_files PRIVATE osmo_gsm osmo_flags pthread m)
	add_test(NAME osmocom.sim_files COMMAND test_sim_files)
	add_executable(test_l23_time test_l23_time.c "${inproc}/l23_time.c")
	target_include_directories(test_l23_time PRIVATE "${siegsm_inc}" "${inproc}"
		"${CMAKE_CURRENT_LIST_DIR}/../../../src")
	target_link_libraries(test_l23_time PRIVATE osmo_flags osmo_gsm)
	add_test(NAME osmocom.network_time COMMAND test_l23_time)
	add_executable(test_l23_status test_l23_status.c "${inproc}/l23_status.c"
		"${inproc}/l23_cell.c" "${inproc}/l23_names.c" "${CMAKE_CURRENT_LIST_DIR}/../../../src/sms.c")
	target_include_directories(test_l23_status PRIVATE "${siegsm_inc}" "${inproc}"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include")
	target_compile_options(test_l23_status PRIVATE -UNDEBUG)
	target_link_libraries(test_l23_status PRIVATE osmo_flags l23_common osmo_gsm)
	add_test(NAME osmocom.registration COMMAND test_l23_status)
	add_executable(test_paging_loss test_paging_loss.c)
	target_include_directories(test_paging_loss PRIVATE "${l23}/include"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_paging_loss PRIVATE -UNDEBUG)
	target_link_libraries(test_paging_loss PRIVATE l23_common osmo_flags pthread m)
	add_test(NAME osmocom.paging_loss COMMAND test_paging_loss)
	add_executable(test_l23_call test_l23_call.c "${inproc}/l23_call.c")
	target_include_directories(test_l23_call PRIVATE "${siegsm_inc}"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include")
	target_link_libraries(test_l23_call PRIVATE osmo_flags pthread)
	add_test(NAME osmocom.call_control COMMAND test_l23_call)
	add_executable(test_l23_sms test_l23_sms.c "${inproc}/l23_sms.c")
	target_include_directories(test_l23_sms PRIVATE "${siegsm_inc}"
		"${CMAKE_CURRENT_LIST_DIR}/../../../include"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include")
	target_link_libraries(test_l23_sms PRIVATE osmo_flags pthread)
	add_test(NAME osmocom.sms_release COMMAND test_l23_sms)
	add_executable(test_pco_dns test_pco_dns.c "${inproc}/l23_pdp.c")
	target_include_directories(test_pco_dns PRIVATE "${siegsm_inc}")
	target_compile_options(test_pco_dns PRIVATE -UNDEBUG)
	target_link_libraries(test_pco_dns PRIVATE osmo_core osmo_flags)
	add_test(NAME osmocom.pco_dns COMMAND test_pco_dns)
	# grr.c as the phone's build patches it, without the patch's other files.
	set(grr_dir "${CMAKE_CURRENT_BINARY_DIR}/gen/patched-grr")
	set(grr_src src/host/layer23/src/modem)
	set(grr_patch "${CMAKE_CURRENT_LIST_DIR}/../../../third_party/osmocom/patches/modem-gprs-in-mobile.patch")
	add_custom_command(OUTPUT "${grr_dir}/${grr_src}/grr.c"
		COMMAND ${CMAKE_COMMAND} -E remove_directory "${grr_dir}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${grr_dir}/${grr_src}"
		COMMAND ${CMAKE_COMMAND} -E copy "${FW89_OSMOCOM_SRC}/osmocom-bb/${grr_src}/grr.c" "${grr_dir}/${grr_src}"
		COMMAND ${CMAKE_COMMAND} -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
			git -C "${grr_dir}" apply -p2 "--include=${grr_src}/grr.c" "${grr_patch}"
		DEPENDS "${FW89_OSMOCOM_SRC}/osmocom-bb/${grr_src}/grr.c" "${grr_patch}" VERBATIM)
	add_executable(test_grr test_grr.c "${grr_dir}/${grr_src}/grr.c")
	set_source_files_properties("${grr_dir}/${grr_src}/grr.c" PROPERTIES HEADER_FILE_ONLY ON)
	target_include_directories(test_grr PRIVATE "${grr_dir}/${grr_src}" "${siegsm_inc}"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23/include" "${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_grr PRIVATE -UNDEBUG -fsanitize=address,undefined -fno-sanitize-recover=all)
	target_link_options(test_grr PRIVATE -fsanitize=address,undefined)
	target_link_libraries(test_grr PRIVATE osmo_gsm osmo_core osmo_flags)
	add_test(NAME osmocom.grr COMMAND test_grr)
endif()

enable_language(C)
set(sms_root "${CMAKE_CURRENT_LIST_DIR}/../../..")
add_executable(test_sms_codec test_sms.c "${sms_root}/src/sms.c")
target_include_directories(test_sms_codec PRIVATE "${sms_root}/include")
target_compile_options(test_sms_codec PRIVATE -Wall -Wextra -Wpedantic -Werror)
add_test(NAME osmocom.sms_codec COMMAND test_sms_codec)

if(TARGET osmo_isdn)
	add_executable(test_lapd_suspend test_lapd_suspend.c)
	target_link_libraries(test_lapd_suspend PRIVATE osmo_isdn osmo_flags)
	add_test(NAME osmocom.lapd_suspend COMMAND test_lapd_suspend)
endif()

if(TARGET l23_common)
	include("${sms_root}/third_party/osmocom/mobile-patch.cmake")
	set(l23 "${FW89_OSMOCOM_SRC}/osmocom-bb/src/host/layer23")
	# Include the patched reader to exercise the private SIM callbacks.
	get_target_property(plmn_src l23_common PLMN_SRC)
	add_executable(test_plmn test_plmn.c)
	add_dependencies(test_plmn l23_common)
	target_compile_definitions(test_plmn PRIVATE SIEGSM_SIM_ECC)
	target_include_directories(test_plmn PRIVATE "${siegsm_inc}" "${plmn_src}" "${l23}/include")
	target_compile_options(test_plmn PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_plmn PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_plmn PRIVATE osmo_gsm osmo_flags pthread m)
	add_test(NAME osmocom.sim_plmn COMMAND test_plmn)

	add_executable(test_l23_bands test_l23_bands.c "${l23}/src/mobile/gsm48_mm.c")
	# Drive the private classmark encoder with the same patches as the phone.
	osmo_mobile_patch(test_l23_bands rxqual gsm48_rr.c ${SIEGSM_RR_PATCHES})
	set(rr_dir "${CMAKE_CURRENT_BINARY_DIR}/gen/patched-rxqual/src/host/layer23/src/mobile")
	set_source_files_properties("${rr_dir}/gsm48_rr.c" PROPERTIES HEADER_FILE_ONLY ON)
	target_include_directories(test_l23_bands PRIVATE "${inproc}" "${siegsm_inc}" "${rr_dir}"
		"${siegsm_inc}" "${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_l23_bands PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_l23_bands PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_l23_bands PRIVATE l23_common osmo_flags)
	add_test(NAME osmocom.bands COMMAND test_l23_bands)

	# Include the generated code so the test can drive its private call list and timers.
	add_executable(test_dtmf test_dtmf.c)
	osmo_mobile_patch(test_dtmf dtmf mnccms.c ${SIEGSM_MNCC_PATCHES})
	set(dtmf_dir "${CMAKE_CURRENT_BINARY_DIR}/gen/patched-dtmf/src/host/layer23/src/mobile")
	set_source_files_properties("${dtmf_dir}/mnccms.c" PROPERTIES HEADER_FILE_ONLY ON)
	target_include_directories(test_dtmf PRIVATE "${dtmf_dir}" "${l23}/include")
	target_compile_options(test_dtmf PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_dtmf PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_dtmf PRIVATE osmo_core osmo_flags)
	add_test(NAME osmocom.dtmf COMMAND test_dtmf)
	add_executable(test_mncc test_mncc.c)
	add_dependencies(test_mncc test_dtmf)
	target_include_directories(test_mncc PRIVATE "${dtmf_dir}" "${l23}/include")
	target_compile_options(test_mncc PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_mncc PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_mncc PRIVATE osmo_core osmo_flags)
	add_test(NAME osmocom.mncc COMMAND test_mncc)

	add_executable(test_sms_rp test_sms_rp.c "${inproc}/l23_sms.c" "${sms_root}/src/sms.c"
		"${l23}/src/mobile/transaction.c")
	osmo_mobile_patch(test_sms_rp sms gsm411_sms.c ${SIEGSM_SMS_PATCHES})
	target_include_directories(test_sms_rp PRIVATE "${siegsm_inc}" "${sms_root}/include" "${l23}/include")
	target_link_libraries(test_sms_rp PRIVATE osmo_flags osmo_gsm pthread)
	add_test(NAME osmocom.sms_rp COMMAND test_sms_rp)

	add_executable(test_ussd test_ussd.c "${inproc}/l23_ussd.c" "${sms_root}/src/sms.c"
		"${l23}/src/mobile/transaction.c")
	osmo_mobile_patch(test_ussd ussd gsm480_ss.c ${SIEGSM_SS_PATCHES})
	target_include_directories(test_ussd PRIVATE "${siegsm_inc}" "${sms_root}/include" "${l23}/include")
	target_link_libraries(test_ussd PRIVATE osmo_flags osmo_gsm pthread)
	add_test(NAME osmocom.ussd COMMAND test_ussd)

	# The cell selection leaving idle during a neighbour cell's search
	# (patches/mobile-leave-idle-neighbour.patch, which the phone's build applies too).
	add_executable(test_cs_leave_idle test_cs_leave_idle.c test_reselection.c "${inproc}/l23_channels.c")
	osmo_mobile_patch(test_cs_leave_idle plmn-sim-insert gsm322.c ${SIEGSM_CS_PATCHES})
	set(cs_dir "${CMAKE_CURRENT_BINARY_DIR}/gen/patched-plmn-sim-insert/src/host/layer23/src/mobile")
	set_source_files_properties("${cs_dir}/gsm322.c" PROPERTIES HEADER_FILE_ONLY ON)
	target_include_directories(test_cs_leave_idle PRIVATE "${cs_dir}")
	add_custom_target(test_rr_source DEPENDS "${rr_dir}/gsm48_rr.c")
	add_dependencies(test_l23_bands test_rr_source)
	add_dependencies(test_cs_leave_idle test_rr_source)
	target_compile_options(test_cs_leave_idle PRIVATE -ffunction-sections -fdata-sections)
	target_link_options(test_cs_leave_idle PRIVATE -Wl,--gc-sections)
	target_include_directories(test_cs_leave_idle PRIVATE "${rr_dir}" "${siegsm_inc}" "${inproc}"
		"${siegsm_inc}" "${l23}/include"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_link_libraries(test_cs_leave_idle PRIVATE l23_common osmo_flags pthread m)
	add_test(NAME osmocom.cs_leave_idle COMMAND test_cs_leave_idle)
endif()

if(TARGET osmo_gsm)
	add_executable(test_hopping test_hopping.c)
	target_include_directories(test_hopping PRIVATE
		"${CMAKE_CURRENT_LIST_DIR}/../../../platform/gsm-l1"
		"${CMAKE_CURRENT_LIST_DIR}/../../../platform/gsm-l1/sgold2" "${siegsm_inc}")
	target_compile_options(test_hopping PRIVATE -UNDEBUG)
	target_link_libraries(test_hopping PRIVATE osmo_gsm osmo_flags)
	add_test(NAME osmocom.hopping COMMAND test_hopping)
endif()

if(TARGET l23_mobile)
	add_executable(test_packet_attach test_packet_attach.c)
	osmo_l23_patch(test_packet_attach modem packet-attach app_modem.c)
	target_include_directories(test_packet_attach PRIVATE "${l23}/include" "${siegsm_inc}" "${inproc}")
	target_compile_options(test_packet_attach PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_packet_attach PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_packet_attach PRIVATE osmo_flags)
	add_test(NAME osmocom.packet_attach COMMAND test_packet_attach)

	# LLC to SM, the modem app's glue as the phone's build patches it, and the port's retry policy.
	get_target_property(gprs_inc osmo_gprs_gmm INCLUDE_DIRECTORIES)
	set(patches "${sms_root}/third_party/osmocom/patches")
	add_executable(test_packet_data test_packet_data.c "${inproc}/l23_gprs_retry.c"
		"${inproc}/l23_gprs_area.c" "${inproc}/l23_gprs_sim.c"
		"${inproc}/l23_apn.c")
	osmo_l23_patch(test_packet_data modem packet-attach app_modem.c)
	osmo_l23_patch(test_packet_data modem gmm-results gmm.c "${patches}/modem-registration.patch")
	osmo_l23_patch(test_packet_data modem pdp-results sm.c "${patches}/modem-pdp-modify.patch")
	osmo_l23_patch(test_packet_data modem llc-unexpected llc.c)
	osmo_l23_patch(test_packet_data modem tun-alloc sndcp.c "${patches}/modem-xid-answer.patch")
	set_source_files_properties(
		"${CMAKE_CURRENT_BINARY_DIR}/gen/patched-packet-attach/src/host/layer23/src/modem/app_modem.c"
		PROPERTIES COMPILE_DEFINITIONS "l23_app_init=modem_app_init")
	target_include_directories(test_packet_data BEFORE PRIVATE ${gprs_inc})
	target_include_directories(test_packet_data PRIVATE "${l23}/include" "${siegsm_inc}" "${inproc}"
		"${sms_root}/third_party/osmocom/port" "${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_packet_data PRIVATE -UNDEBUG)
	target_link_options(test_packet_data PRIVATE
		-Wl,--wrap=osmo_gprs_rlcmac_prim_upper_down,--wrap=osmo_netdev_add_addr,--wrap=osmo_netdev_ifupdown
		-Wl,--wrap=osmo_tundev_open,--wrap=osmo_tundev_send
		-Wl,--wrap=osmo_clock_gettime,--wrap=osmo_gettimeofday)
	target_link_libraries(test_packet_data PRIVATE l23_common osmo_gprs_gmm osmo_gprs_sm osmo_flags pthread m)
	add_dependencies(test_packet_data test_packet_attach)
	foreach(mode sack unknown_sapi xid segments messages unanswered new_area refused_sim refused_plmn
			refused_area congestion identity accept_repeated detach_reattach detach_loop detach_network radio_off
			rau_unanswered rau_refused cell_update area area_attaching area_updating area_refused area_busy
			periodic new_cell_retry combined combined_moved combined_partial combined_refused
			combined_unanswered combined_lost combined_detach si13_late mode_change request_ies equivalent
			sim_identity sim_key sim_without auth_reject pdp_request pdp_unanswered pdp_refused
			suspended pdp_deactivated pdp_sapi pdp_address sm_messages deactivate_repeated
			deactivate_answered deactivate_status deactivate_unknown deactivate_both
			deactivate_detached apn_default apn_own apn_change apn_unblocks apn_names modify modify_address modify_wrong modify_early)
		add_test(NAME osmocom.packet_data_${mode} COMMAND test_packet_data ${mode})
	endforeach()

	add_executable(test_pdch_msgb test_pdch_msgb.c)
	osmo_l23_patch(test_pdch_msgb modem pdch-msgb-free rlcmac.c)
	target_include_directories(test_pdch_msgb PRIVATE "${l23}/include")
	target_compile_options(test_pdch_msgb PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_pdch_msgb PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_pdch_msgb PRIVATE l23_common osmo_gprs_rlcmac osmo_gprs_gmm osmo_flags)
	add_test(NAME osmocom.pdch_msgb COMMAND test_pdch_msgb)

	add_executable(test_circuit_access test_circuit_access.c)
	target_include_directories(test_circuit_access BEFORE PRIVATE ${gprs_inc})
	target_include_directories(test_circuit_access PRIVATE "${inproc}" "${siegsm_inc}" "${l23}/include"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_circuit_access PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_circuit_access PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_circuit_access PRIVATE l23_common osmo_flags pthread m)
	add_dependencies(test_circuit_access test_packet_data)
	add_test(NAME osmocom.circuit_access COMMAND test_circuit_access)

	add_executable(test_packet_carriers test_packet_carriers.c "${inproc}/l23_packet_carriers.c"
		"${inproc}/l1ctl_inproc.c")
	target_include_directories(test_packet_carriers BEFORE PRIVATE ${gprs_inc})
	target_include_directories(test_packet_carriers PRIVATE "${inproc}" "${siegsm_inc}" "${l23}/include"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_packet_carriers PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_packet_carriers PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_packet_carriers PRIVATE osmo_gprs_rlcmac l23_common osmo_flags pthread m)
	add_dependencies(test_packet_carriers test_packet_data)
	add_test(NAME osmocom.packet_carriers COMMAND test_packet_carriers)

	# A change of the packet channel through RLC/MAC, the port, the bridge and layer 1 (l1_pdch.c).
	set(l1 "${CMAKE_CURRENT_LIST_DIR}/../../../platform/gsm-l1")
	add_library(packet_change_l1 OBJECT packet_change_l1.c "${l1}/l1_pdch.c" "${l1}/l1_ptcch.c"
		"${l1}/l1_pktqual.c" "${l1}/l1_level.c")
	target_include_directories(packet_change_l1 PRIVATE "${siegsm_inc}" "${l1}" "${l1}/sgold2" ../platform
		"${CMAKE_CURRENT_LIST_DIR}/../../../platform/sim")
	add_library(packet_change_port OBJECT packet_change_port.c "${inproc}/l23_packet_carriers.c"
		"${inproc}/l1ctl_inproc.c")
	add_executable(test_packet_change test_packet_change.c $<TARGET_OBJECTS:packet_change_l1>
		$<TARGET_OBJECTS:packet_change_port>)
	foreach(target packet_change_port test_packet_change)
		target_include_directories(${target} BEFORE PRIVATE ${gprs_inc})
		target_include_directories(${target} PRIVATE "${inproc}" "${siegsm_inc}" ../../../include
			"${l23}/include" "${FW89_OSMOCOM_SRC}/osmocom-bb/include")
		target_link_libraries(${target} PRIVATE osmo_gprs_rlcmac l23_common osmo_flags pthread m)
		add_dependencies(${target} test_packet_data)
	endforeach()
	foreach(target packet_change_l1 packet_change_port test_packet_change)
		target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	endforeach()
	target_link_options(test_packet_change PRIVATE -Wl,--gc-sections -Wl,--wrap=osmo_l1ctl_inproc_rx)
	foreach(case slot carrier hopping both)
		add_test(NAME osmocom.packet_change_${case} COMMAND test_packet_change ${case})
	endforeach()

	add_executable(test_rr test_rr.c)
	add_dependencies(test_rr test_rr_source)
	target_include_directories(test_rr PRIVATE "${rr_dir}" "${inproc}" "${siegsm_inc}" "${l23}/include"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_rr PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_rr PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_rr PRIVATE l23_mobile l23_common osmo_flags pthread m)
	add_test(NAME osmocom.rr COMMAND test_rr)

	add_executable(test_handover_link test_handover_link.c)
	add_dependencies(test_handover_link test_rr_source)
	target_include_directories(test_handover_link PRIVATE "${rr_dir}" "${inproc}" "${siegsm_inc}" "${l23}/include"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_handover_link PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_handover_link PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_handover_link PRIVATE l23_mobile l23_common osmo_flags pthread m)
	add_test(NAME osmocom.handover_link COMMAND test_handover_link)

	add_executable(test_mm_disabled test_mm_disabled.c)
	osmo_mobile_patch(test_mm_disabled mm-no-cell-quiet gsm48_mm.c ${SIEGSM_MM_PATCHES})
	set(mm_dir "${CMAKE_CURRENT_BINARY_DIR}/gen/patched-mm-no-cell-quiet/src/host/layer23/src/mobile")
	set_source_files_properties("${mm_dir}/gsm48_mm.c" PROPERTIES HEADER_FILE_ONLY ON)
	target_include_directories(test_mm_disabled PRIVATE "${mm_dir}" "${l23}/include" "${siegsm_inc}")
	target_compile_options(test_mm_disabled PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_mm_disabled PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_mm_disabled PRIVATE l23_mobile osmo_flags pthread m)
	add_test(NAME osmocom.mm_disabled COMMAND test_mm_disabled)

	add_executable(test_mm test_mm.c)
	add_custom_target(test_mm_source DEPENDS "${mm_dir}/gsm48_mm.c")
	add_dependencies(test_mm test_mm_source)
	add_dependencies(test_mm_disabled test_mm_source)
	target_include_directories(test_mm PRIVATE "${mm_dir}" "${l23}/include" "${siegsm_inc}")
	target_compile_options(test_mm PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_mm PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_mm PRIVATE l23_mobile osmo_flags pthread m)
	add_test(NAME osmocom.mm COMMAND test_mm)

	add_executable(test_network_search test_network_search.c "${inproc}/l23_network.c" "${inproc}/l23_channels.c"
		"${inproc}/l23_names.c" "${plmn_src}/networks.c")
	add_custom_target(test_network_search_source DEPENDS "${cs_dir}/gsm322.c")
	add_dependencies(test_network_search test_network_search_source)
	add_dependencies(test_network_search_source test_cs_leave_idle)
	target_include_directories(test_network_search PRIVATE "${cs_dir}" "${l23}/include" "${siegsm_inc}" "${inproc}")
	target_compile_options(test_network_search PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_network_search PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_network_search PRIVATE l23_mobile osmo_flags pthread m)
	add_test(NAME osmocom.network_search COMMAND test_network_search)

	add_executable(test_cc test_cc.c)
	osmo_mobile_patch(test_cc t310 gsm48_cc.c ${SIEGSM_CC_PATCHES})
	set(cc_dir "${CMAKE_CURRENT_BINARY_DIR}/gen/patched-t310/src/host/layer23/src/mobile")
	set_source_files_properties("${cc_dir}/gsm48_cc.c" PROPERTIES HEADER_FILE_ONLY ON)
	target_include_directories(test_cc PRIVATE "${cc_dir}" "${l23}/include"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_cc PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_cc PRIVATE -Wl,--gc-sections)
	target_link_libraries(test_cc PRIVATE l23_mobile osmo_flags pthread m)
	add_test(NAME osmocom.cc COMMAND test_cc)

	# MM, CC, the call list and the call glue as the phone has them; RR is played.
	add_executable(test_reestablish test_reestablish.c call_list.c)
	add_dependencies(test_reestablish test_dtmf)
	target_include_directories(test_reestablish PRIVATE "${dtmf_dir}" "${inproc}" "${siegsm_inc}" "${l23}/include"
		"${FW89_OSMOCOM_SRC}/osmocom-bb/include")
	target_compile_options(test_reestablish PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
	target_link_options(test_reestablish PRIVATE -Wl,--gc-sections -Wl,--wrap=gsm48_rr_downmsg
		-Wl,--wrap=l23_vty_ms_notify -Wl,--wrap=mobile_prim_ntfy_mm_status -Wl,--wrap=gsm_subscr_write_loci)
	target_link_libraries(test_reestablish PRIVATE l23_mobile l23_common osmo_flags pthread m)
	add_test(NAME osmocom.reestablish COMMAND test_reestablish)
endif()
