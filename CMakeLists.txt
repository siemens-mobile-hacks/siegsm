# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
	project(siegsm LANGUAGES C)
	include(CTest)
	set(OSMO_PORT linux)
endif()

set(FW89_OSMOCOM_SRC "${CMAKE_CURRENT_SOURCE_DIR}/build/osmocom-src" CACHE PATH
	"Pinned sources from tools/telephony/fetch_osmocom.py")
option(SIEGSM_OSMOCOM "Build the Osmocom upper layers" ON)

add_library(siegsm_pps STATIC EXCLUDE_FROM_ALL platform/sim/pps.c)
target_include_directories(siegsm_pps PUBLIC platform/sim include)
target_compile_features(siegsm_pps PUBLIC c_std_17)

# Layer 1 and the SIM driver: hardware and OS only through include/siegsm/port (doc/api.md). A
# firmware may compile these sources in its own build instead (FW89: its NuttX chip library).
# platform/gsm-l1/sgold2 and platform/gsm-l1/sgold hold the parts that depend on the chip, one of the
# two in a build.
set(SIEGSM_L1_CHIP sgold2 CACHE STRING "The baseband of layer 1: sgold2 or sgold")
file(GLOB SIEGSM_L1_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/platform/gsm-l1/*.c"
	"${CMAKE_CURRENT_SOURCE_DIR}/platform/gsm-l1/${SIEGSM_L1_CHIP}/*.c")
set(SIEGSM_L1_SOURCES ${SIEGSM_L1_SOURCES} "${CMAKE_CURRENT_SOURCE_DIR}/platform/sim/card.c"
	"${CMAKE_CURRENT_SOURCE_DIR}/platform/sim/pps.c" "${CMAKE_CURRENT_SOURCE_DIR}/platform/sim/sim_info.c")
add_library(siegsm_l1 STATIC ${SIEGSM_L1_SOURCES})
target_include_directories(siegsm_l1 PUBLIC include PRIVATE platform/gsm-l1
	platform/gsm-l1/${SIEGSM_L1_CHIP} platform/sim)
target_compile_features(siegsm_l1 PUBLIC c_std_17)
target_compile_options(siegsm_l1 PRIVATE -Wall -Wextra -Werror)

if(SIEGSM_OSMOCOM)
	add_subdirectory(third_party/osmocom)
endif()

if(OSMO_PORT STREQUAL "inproc")
	if(NOT SIEGSM_OSMOCOM)
		message(FATAL_ERROR "The in-process stack requires the full Osmocom stack")
	endif()
	add_library(siegsm STATIC src/l1.c src/sms.c src/stk.c src/cbch.c src/siegsm.c)
	target_include_directories(siegsm PUBLIC include)
	target_link_libraries(siegsm PUBLIC l23_both_main l23_gprs)
	target_compile_definitions(siegsm PRIVATE _POSIX_C_SOURCE=200809L)
	target_compile_features(siegsm PRIVATE c_std_17)
	# The firmware supplies the exit hook and the GPRS startup hook; l23_state.c counts the
	# GPRS attaches that fail behind the modem app's GMM callback.
	target_link_options(siegsm INTERFACE -Wl,--wrap=exit -Wl,--wrap=_exit -Wl,--wrap=l23_vty_init
		-Wl,--wrap=osmo_gprs_gmm_prim_set_up_cb)
elseif(BUILD_TESTING)
	add_subdirectory(test/host/platform)
	add_library(siegsm_port_host STATIC port/host/os.c port/host/log.c port/host/net.c)
	target_include_directories(siegsm_port_host PUBLIC include)
	target_compile_features(siegsm_port_host PRIVATE c_std_17)
	target_compile_options(siegsm_port_host PRIVATE -Wall -Wextra -Wpedantic -Werror)
	find_package(Threads REQUIRED)
	target_link_libraries(siegsm_port_host PUBLIC Threads::Threads)
	add_executable(test_port_host test/host/port/test_port_host.c)
	target_compile_features(test_port_host PRIVATE c_std_17)
	target_compile_options(test_port_host PRIVATE -Wall -Wextra -Werror)
	target_link_libraries(test_port_host PRIVATE siegsm_port_host)
	add_test(NAME port.test_port_host COMMAND test_port_host)
	add_executable(test_sim_menu test/host/platform/test_stk.c src/stk.c src/sms.c)
	target_include_directories(test_sim_menu PRIVATE include)
	add_test(NAME platform.test_sim_menu COMMAND test_sim_menu)
	add_executable(test_api test/host/api/test_api.c src/siegsm.c)
	target_include_directories(test_api PRIVATE include src)
	target_compile_features(test_api PRIVATE c_std_17)
	target_compile_options(test_api PRIVATE -Wall -Wextra -Wpedantic -Werror)
	add_test(NAME api.test_api COMMAND test_api)
	find_package(Python3 REQUIRED COMPONENTS Interpreter)
	foreach(test test_gsmnet test_hostnet)
		add_test(NAME tools.${test} COMMAND "${Python3_EXECUTABLE}" -B -m unittest -v ${test}
			WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/test/host/tools")
	endforeach()
	if(SIEGSM_OSMOCOM)
		set(FW89_PYTHON "${Python3_EXECUTABLE}")
		add_subdirectory(test/host/osmocom)
	endif()
endif()
