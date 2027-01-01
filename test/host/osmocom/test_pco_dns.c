/* SPDX-License-Identifier: MIT */
/* The name server of an activated context's protocol configuration options: the first one. */
#include <assert.h>
#include <string.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <siegsm/l23/osmo_l23_pdp.h>

static uint8_t found[4];
static unsigned n;

int siegsm_net_dns_server(const uint8_t addr[4]) {
	memcpy(found, addr, 4);
	n++;
	return 0;
}

/* The last octet of the one server an answer gives, 0 for none. */
static unsigned server(const uint8_t *pco, size_t len) {
	n = 0;
	memset(found, 0, sizeof(found));
	osmo_l23_pco_dns(pco, (uint8_t)len);
	assert(n == !!found[3]);
	return found[3];
}

#define SERVERS 0x81, 6, 10, 0, 0, 1, 0x83, 6, 10, 0, 0, 2

/* An IPCP packet of this code and length field with an address and both servers. */
static unsigned ipcp(uint8_t code, uint8_t id, uint16_t length, uint8_t len) {
	uint8_t pco[] = {0x80, 0x80, 0x21, len, code, id, (uint8_t)(length >> 8), (uint8_t)length,
	                 3, 6, 10, 0, 0, 9, SERVERS};

	return server(pco, 4u + len);
}

int main(void) {
	static const struct log_info logs = {0};

	osmo_init_logging2(NULL, &logs);
	for (unsigned id = 0; id < 256; id++) {
		assert(ipcp(3, (uint8_t)id, 22, 22) == 1); /* Configure-Nak */
		assert(!memcmp(found, (uint8_t[]){10, 0, 0, 1}, 4));
		assert(ipcp(2, (uint8_t)id, 22, 22) == 1); /* Configure-Ack */
		assert(ipcp(1, (uint8_t)id, 22, 22) == 0); /* Configure-Request */
		assert(ipcp(4, (uint8_t)id, 22, 22) == 0); /* Configure-Reject: the MS's own values */
	}
	/* What the length field leaves out is not an option. */
	assert(ipcp(3, 1, 16, 22) == 1);
	assert(ipcp(3, 1, 4, 22) == 0 && ipcp(3, 1, 3, 22) == 0 && ipcp(3, 1, 23, 22) == 0);
	assert(ipcp(3, 1, 22, 3) == 0);

	/* The address as an identifier of its own. */
	const uint8_t plain[] = {0x80, 0, 0x0d, 4, 10, 0, 0, 3, 0x80, 0x0d, 4, 10, 0, 0, 4, 0, 0x0d, 4, 10};
	assert(server(plain, sizeof(plain)) == 3);

	/* 0.0.0.0 is none: the secondary one, the identifier after it, or none at all. */
	const uint8_t secondary[] = {0x80, 0x80, 0x21, 16, 2, 1, 0, 16, 0x81, 6, 0, 0, 0, 0,
	        0x83, 6, 10, 0, 0, 2, 0, 0x0d, 4, 10, 0, 0, 3};
	assert(server(secondary, sizeof(secondary)) == 2);
	const uint8_t other[] = {0x80, 0x80, 0x21, 10, 2, 1, 0, 10, 0x81, 6, 0, 0, 0, 0,
	        0, 0x0d, 4, 0, 0, 0, 0, 0, 0x0d, 4, 10, 0, 0, 3};
	assert(server(other, sizeof(other)) == 3);
	assert(server(other, sizeof(other) - 7) == 0);
	/* Both forms, as networks send them. */
	const uint8_t both[] = {0x80, 0x80, 0x21, 16, 2, 1, 0, 16, 0x81, 6, 10, 0, 0, 1,
	        0x83, 6, 0, 0, 0, 0, 0, 0x0d, 4, 10, 0, 0, 1, 0, 0x0d, 4, 0, 0, 0, 0};
	assert(server(both, sizeof(both)) == 1);
	return 0;
}
