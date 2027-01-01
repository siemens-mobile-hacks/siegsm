/* SPDX-License-Identifier: MIT */
/*
 * The network side of a PDP context (doc/api.md, section 4.6). The IP packets themselves go
 * through libosmocore's osmo_tundev and osmo_netdev API (<osmocom/core/tun.h>,
 * <osmocom/core/netdev.h>): libosmocore implements it on Linux, an embedded host in its Osmocom
 * port directory.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The first DNS server the network gave with an accepted PDP context (IPv4, network byte order);
 * 0.0.0.0 doesn't count. Runs on the layer23 thread. 0 or a negative errno; a failure is logged and
 * otherwise ignored. */
int siegsm_net_dns_server(const uint8_t addr[4]);

#ifdef __cplusplus
}
#endif
