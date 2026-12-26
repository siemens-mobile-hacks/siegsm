/* SPDX-License-Identifier: MIT */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define L23_APN_NAME   64 /* with the NUL */
#define L23_APN_SECRET 48

struct l23_apn {
	char name[L23_APN_NAME]; /* TS 23.003 9.1: labels of letters, digits and "-" with dots between them */
	char user[L23_APN_SECRET], password[L23_APN_SECRET]; /* "" without; sent as PAP */
};

/*
 * The access point of the packet data, in place of the configuration's name (which stays the one after
 * NULL). From any thread, also before the stack runs. A running session ends and starts again with it;
 * a network that refused the last one is asked again. 0, or -EINVAL for a name that isn't one.
 */
int osmo_l23_apn_set(const struct l23_apn *apn);

#ifdef __cplusplus
}
#endif
