# SPDX-License-Identifier: MIT
#
# The Osmocom stack as FW89 patches it (third_party/osmocom/patches).
add_test(NAME osmocom.ms_capability COMMAND "${FW89_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/test_ms_capability.py")

# RLC/MAC itself, built for the host from the fetched sources (tools/telephony/fetch_osmocom.py)
# with FW89's patches; without the sources the test is not made.
if(NOT TARGET osmo_gprs_rlcmac AND EXISTS "${FW89_OSMOCOM_SRC}/libosmo-gprs/src/rlcmac/rlcmac.c")
	enable_language(C)
	set(OSMO_PORT linux)
	add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../../third_party/osmocom" osmocom EXCLUDE_FROM_ALL)
endif()
if(TARGET osmo_gprs_rlcmac)
	add_executable(test_rlcmac_dl_ass_access rlcmac_dl_ass_access.c)
	target_link_libraries(test_rlcmac_dl_ass_access PRIVATE osmo_gprs_rlcmac osmo_flags)
	add_test(NAME osmocom.rlcmac_dl_ass_access COMMAND test_rlcmac_dl_ass_access)
endif()
