/* SPDX-License-Identifier: MIT */
/*
 * NuttX's libc as libosmocore expects it: the plain getopt variables of osmo_nuttx.h kept in step
 * with NuttX's per-task ones, and a getppid() for osmo_daemonize() (NuttX has it only with
 * CONFIG_SCHED_HAVE_PARENT).
 */
#include <getopt.h>
#include <unistd.h>

#include "osmo_nuttx.h"

/* --- getopt --------------------------------------------------------------------------------- */
char *optarg;
int optind = 1, opterr = 1, optopt;

#undef getopt_long
int osmo_port_getopt_long(int argc, char *const argv[], const char *optstring,
	const struct option *longopts, int *longindex)
{
	int c;

	*getoptindp() = optind;
	*getopterrp() = opterr;
	c = getopt_long(argc, argv, optstring, longopts, longindex);
	optarg = *getoptargp();
	optind = *getoptindp();
	optopt = *getoptoptp();
	return c;
}

pid_t getppid(void)
{
	return 0;
}
