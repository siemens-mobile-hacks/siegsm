# SPDX-License-Identifier: MIT
# Use the same patched transaction handler for the phone and host tests.
function(osmo_mobile_patch target name file)
	set(patch "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/patches/mobile-${name}.patch")
	set(dir "${CMAKE_CURRENT_BINARY_DIR}/gen/patched-${name}")
	set(src "src/host/layer23/src/mobile")
	set(original "${FW89_OSMOCOM_SRC}/osmocom-bb/${src}/${file}")
	add_custom_command(OUTPUT "${dir}/${src}/${file}"
		COMMAND ${CMAKE_COMMAND} -E remove_directory "${dir}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${dir}/${src}"
		COMMAND ${CMAKE_COMMAND} -E copy "${original}" "${dir}/${src}"
		COMMAND ${CMAKE_COMMAND} -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}" git -C "${dir}"
			apply -p2 --check "${patch}"
		COMMAND ${CMAKE_COMMAND} -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}" git -C "${dir}"
			apply -p2 "${patch}"
		DEPENDS "${original}" "${patch}" VERBATIM)
	target_sources(${target} PRIVATE "${dir}/${src}/${file}")
endfunction()
