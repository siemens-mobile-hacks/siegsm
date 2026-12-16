# SPDX-License-Identifier: MIT
# Use the same patched transaction handler for the phone and host tests.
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
