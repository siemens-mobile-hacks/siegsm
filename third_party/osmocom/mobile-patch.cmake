# SPDX-License-Identifier: MIT
# The patches after the first (osmo_l23_patch's name), in order. The host tests build the same files.
set(siegsm_patches "${CMAKE_CURRENT_LIST_DIR}/patches")
set(SIEGSM_RR_PATCHES packet-page initial-report tch-period idle-meas ass-ho-failure
	starting-time assigned-cipher classmark3-bit facch-repeat access-failed
	t3126 first-burst t3122-cell visited-classes-rr packet-suspend handover reestablish-rr
	ass-hopping ass-release hopping-order link-timeout)
set(SIEGSM_MM_PATCHES mm-time lupd-attempts no-suitable-cell t3212-change equivalent-list
	visited-classes-mm combined-update reestablish-mm detach-connection mm-waiting
	number-log-mm detach-released detach-once service-refusal)
set(SIEGSM_CS_PATCHES leave-idle-neighbour measure-again reselection idle-probe search-again search-pause
	forbidden-la-time better-network limited-home equivalent-select
	deaf-cell visited-classes deaf-packet-cell transfer-reselection call-neighbour reestablish-cs
	transfer-bsic ba-kept lone-cell-level cell-times)
set(SIEGSM_CC_PATCHES call-timers status-null reestablish-cc)
set(SIEGSM_MNCC_PATCHES emergency-bearer refuse-data-calls dialled-ref modify-reject)
set(SIEGSM_SMS_PATCHES sms-send sms-download)
set(SIEGSM_SS_PATCHES ussd-phase1)
foreach(list SIEGSM_RR_PATCHES SIEGSM_MM_PATCHES SIEGSM_CS_PATCHES SIEGSM_CC_PATCHES
	SIEGSM_MNCC_PATCHES SIEGSM_SMS_PATCHES SIEGSM_SS_PATCHES)
	list(TRANSFORM ${list} REPLACE "(.+)" "${siegsm_patches}/mobile-\\1.patch")
endforeach()

function(osmo_mobile_patch target name file)
	osmo_l23_patch(${target} mobile ${name} ${file} ${ARGN})
endfunction()

function(osmo_l23_patch target component name file)
	set(patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/patches/${component}-${name}.patch")
	set(dir "${CMAKE_CURRENT_BINARY_DIR}/gen/patched-${name}")
	set(src "src/host/layer23/src/${component}")
	set(original "${FW89_OSMOCOM_SRC}/osmocom-bb/${src}/${file}")
	# Further patches (ARGN, full paths) are applied after the first, in order, as the phone's
	# build applies them.
	set(patches "${patch}" ${ARGN})
	set(apply_cmds)
	foreach(p ${patches})
		list(APPEND apply_cmds
			COMMAND ${CMAKE_COMMAND} -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
				git -C "${dir}" apply -p2 --check "${p}"
			COMMAND ${CMAKE_COMMAND} -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
				git -C "${dir}" apply -p2 "${p}")
	endforeach()
	add_custom_command(OUTPUT "${dir}/${src}/${file}"
		COMMAND ${CMAKE_COMMAND} -E remove_directory "${dir}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${dir}/${src}"
		COMMAND ${CMAKE_COMMAND} -E copy "${original}" "${dir}/${src}"
		${apply_cmds}
		DEPENDS "${original}" ${patches} VERBATIM)
	target_sources(${target} PRIVATE "${dir}/${src}/${file}")
endfunction()
