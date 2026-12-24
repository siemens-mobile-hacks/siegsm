/* SPDX-License-Identifier: MIT */
/* The name servers of an activated context's protocol configuration options. */
#include <assert.h>
#include <string.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <siegsm/l23/osmo_l23_pdp.h>

static uint8_t found[4][4];
static unsigned n;

int siegsm_net_dns_server(const uint8_t addr[4]) {
	assert(n < 4);
	memcpy(found[n++], addr, 4);
	return 0;
}

#define SERVERS 0x81, 6, 10, 0, 0, 1, 0x83, 6, 10, 0, 0, 2

/* An IPCP packet of this code and length field with an address and both servers. */
static unsigned ipcp(uint8_t code, uint8_t id, uint16_t length, uint8_t len) {
	uint8_t pco[] = {0x80, 0x80, 0x21, len, code, id, (uint8_t)(length >> 8), (uint8_t)length,
	                 3, 6, 10, 0, 0, 9, SERVERS};

	n = 0;
	osmo_l23_pco_dns(pco, (uint8_t)(4 + len));
	return n;
}

int main(void) {
	static const struct log_info logs = {0};

	osmo_init_logging2(NULL, &logs);
	for (unsigned id = 0; id < 256; id++) {
		assert(ipcp(3, (uint8_t)id, 22, 22) == 2); /* Configure-Nak */
		assert(!memcmp(found[0], (uint8_t[]){10, 0, 0, 1}, 4) && !memcmp(found[1], (uint8_t[]){10, 0, 0, 2}, 4));
		assert(ipcp(2, (uint8_t)id, 22, 22) == 2); /* Configure-Ack */
		assert(ipcp(1, (uint8_t)id, 22, 22) == 0); /* Configure-Request */
		assert(ipcp(4, (uint8_t)id, 22, 22) == 0); /* Configure-Reject: the MS's own values */
	}
	/* What the length field leaves out is not an option. */
	assert(ipcp(3, 1, 16, 22) == 1);
	assert(ipcp(3, 1, 4, 22) == 0 && ipcp(3, 1, 3, 22) == 0 && ipcp(3, 1, 23, 22) == 0);
	assert(ipcp(3, 1, 22, 3) == 0);

	/* The address as an identifier of its own. */
	const uint8_t plain[] = {0x80, 0, 0x0d, 4, 10, 0, 0, 3, 0x80, 0x0d, 4, 10, 0, 0, 4, 0, 0x0d, 4, 10};
	n = 0;
	osmo_l23_pco_dns(plain, sizeof(plain));
	assert(n == 2 && found[0][3] == 3 && found[1][3] == 4);
	return 0;
}
