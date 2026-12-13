/* SPDX-License-Identifier: MIT */
/* What Osmocom's configure scripts would find on a glibc Linux host (S8.3 host build). */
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
#define HAVE_EXECINFO_H 1
#define HAVE_DLFCN_H 1
#define HAVE_SYS_EVENTFD_H 1
#define HAVE_SYS_TIMERFD_H 1
#define HAVE_SYS_SIGNALFD_H 1
#define HAVE_LINUX_TCP_H 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_LOCALTIME_R 1
#define HAVE_TM_GMTOFF_IN_TM 1
#define HAVE_GETTID 1
#define HAVE_PTHREAD_GETNAME_NP 1
#define HAVE_SCHED_SETSCHEDULER 1
#define HAVE_SCHED_SETAFFINITY 1
#define HAVE_SCHED_GETAFFINITY 1
#define HAVE_GLIBC_GETRANDOM 1
#define HAVE_DECL_SYS_GETRANDOM 1
#define HAVE_IPV6 1
#define HAVE_IN6_ADDR_S6_ADDR32 1
#define HAVE_LINUX_IF_TUN_H 1
#define HAVE_SETNS 1
#define HAVE_CLONE_NEWNET 1
#define HAVE_UNSHARE 1
#define HAVE_MOUNT 1
#define HAVE_SYS_MOUNT_H 1

/* Left undefined on purpose: EMBEDDED, ENABLE_PSEUDOTALLOC, ENABLE_PLUGIN, ENABLE_LIBMNL,
 * ENABLE_SYSLOG_LOGGING, ENABLE_SYSTEMD_LOGGING (the sources test some with #ifdef). */
