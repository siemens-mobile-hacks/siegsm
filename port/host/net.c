/* SPDX-License-Identifier: MIT */
/* The reference port of siegsm/port/net.h: the host's resolver is the system's, so a PDP
 * context's DNS servers are only reported. */
#include <siegsm/port/log.h>
#include <siegsm/port/net.h>

int siegsm_net_dns_server(const uint8_t addr[4]) {
	siegsm_log(SIEGSM_LOG_INFO, "DNS server %u.%u.%u.%u\n", addr[0], addr[1], addr[2], addr[3]);
	return 0;
}
