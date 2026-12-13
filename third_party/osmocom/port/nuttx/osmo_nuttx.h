/* SPDX-License-Identifier: MIT */
/*
 * Included before every Osmocom source on FW89 (-include). NuttX defines optarg, optind, opterr
 * and optopt as macros over per-task accessors; layer23's l23_app.h has a parameter named optarg,
 * which the macro turns into a different type. Here they become plain variables, kept in step
 * with NuttX's by osmo_port_getopt_long() (osmo_port.c).
 */
#pragma once

#include <getopt.h>
#include <unistd.h>

#undef optarg
#undef optind
#undef opterr
#undef optopt
extern char *optarg;
extern int optind, opterr, optopt;

int osmo_port_getopt_long(int argc, char *const argv[], const char *optstring,
	const struct option *longopts, int *longindex);
#define getopt_long osmo_port_getopt_long
