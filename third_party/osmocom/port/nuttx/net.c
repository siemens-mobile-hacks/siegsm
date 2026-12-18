/* SPDX-License-Identifier: MIT */
/* SieGSM's network port (siegsm/port/net.h) on NuttX: a PDP context's DNS servers go to NuttX's
 * DNS client. */
#include <netinet/in.h>
#include <nuttx/net/dns.h>
#include <string.h>
#include <sys/socket.h>

#include <siegsm/port/net.h>

int siegsm_net_dns_server(const uint8_t addr[4]) {
	struct sockaddr_in sa;

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	memcpy(&sa.sin_addr, addr, 4);
	return dns_add_nameserver((const struct sockaddr *)&sa, sizeof(sa));
}
