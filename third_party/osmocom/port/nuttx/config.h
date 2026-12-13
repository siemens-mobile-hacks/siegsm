/* SPDX-License-Identifier: MIT */
/* What Osmocom's configure scripts would find on FW89's NuttX (S8.3). */
#pragma once

#define PACKAGE_VERSION "fw89-s8.3"
#define VERSION PACKAGE_VERSION

#define HAVE_SYS_SOCKET_H 1
#define HAVE_NETINET_IN_H 1
#define HAVE_POLL_H 1
#define HAVE_SYS_SELECT_H 1
#define HAVE_STRINGS_H 1
#define HAVE_CTYPE_H 1
#define HAVE_SCHED_H 1
#define HAVE_SYS_PARAM_H 1
#define HAVE_SYS_EVENTFD_H 1
#define HAVE_SYS_TIMERFD_H 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_LOCALTIME_R 1
#define HAVE_GETTID 1
#define HAVE_SCHED_SETSCHEDULER 1

/* Left undefined on purpose: EMBEDDED (NuttX has the POSIX threads, poll() and files that
 * libosmocore's full build expects), HAVE_IPV6, HAVE_EXECINFO_H, HAVE_LINUX_*, signalfd,
 * ENABLE_PSEUDOTALLOC, ENABLE_PLUGIN, ENABLE_LIBMNL, ENABLE_SYSLOG_LOGGING,
 * ENABLE_SYSTEMD_LOGGING. */
