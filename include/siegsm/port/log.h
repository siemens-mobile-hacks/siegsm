/* SPDX-License-Identifier: MIT */
/*
 * Diagnostics of layer 1 and the SIM driver (doc/api.md, section 4.3). The host firmware decides
 * where they go. Threads only, never interrupts.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

enum siegsm_log_level {
	SIEGSM_LOG_ERR,
	SIEGSM_LOG_WARN,
	SIEGSM_LOG_INFO,
	SIEGSM_LOG_DEBUG,
};

void siegsm_log(enum siegsm_log_level level, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

#ifdef __cplusplus
}
#endif
