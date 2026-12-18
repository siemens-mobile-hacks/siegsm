/* SPDX-License-Identifier: MIT */
/* Stands in for Samba's lib/replace, which talloc.c includes; only what talloc.c uses. */
#pragma once

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TALLOC_BUILD_VERSION_MAJOR 2
#define TALLOC_BUILD_VERSION_MINOR 5
#define TALLOC_BUILD_VERSION_RELEASE 0

#define HAVE_VA_COPY 1
#define HAVE_INTPTR_T 1
/* No HAVE_CONSTRUCTOR_ATTRIBUTE: talloc's constructor randomises its magic, and in a static link
 * it can run after libosmocore's constructor has allocated its contexts with the old magic, so
 * talloc aborts on them later. talloc keeps its fixed magic instead. */

#ifdef SIEGSM_INPROC
/* C23, which a firmware's C library may lack; talloc only zeroes newly grown memory with it. */
#define memset_explicit(p, c, n) memset(p, c, n)
#endif

#ifndef PRINTF_ATTRIBUTE
#define PRINTF_ATTRIBUTE(a, b) __attribute__((format(__printf__, a, b)))
#endif
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

/* The stack's allocations go to the heap and, when it is short, to the stack's reserve
 * (port/osmo_mem.c). */
#include <siegsm/l23/osmo_mem.h>
#define malloc(size) osmo_mem_malloc(size)
#define realloc(ptr, size) osmo_mem_realloc(ptr, size)
#define free(ptr) osmo_mem_free(ptr)
