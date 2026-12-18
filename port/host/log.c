/* SPDX-License-Identifier: MIT */
/* The reference port of siegsm/port/log.h: lines on stderr, with the level. SIEGSM_LOG_LEVEL in
 * the environment (0 errors .. 3 debug, default 2) drops the more detailed ones. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include <siegsm/port/log.h>

void siegsm_log(enum siegsm_log_level level, const char *fmt, ...) {
	static const char *const names[] = {"error", "warning", "info", "debug"};
	const char *env = getenv("SIEGSM_LOG_LEVEL");
	int max = env ? atoi(env) : SIEGSM_LOG_INFO;
	va_list ap;

	if ((int)level > max)
		return;
	fprintf(stderr, "siegsm %s: ", names[level]);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}
