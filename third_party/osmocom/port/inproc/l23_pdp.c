/* SPDX-License-Identifier: MIT */
/*
 * A PDP context's follow-ups when its TUN comes up (include/osmo_l23_pdp.h): the PCO of the
 * activate accept is read from libosmo-gprs's SM entities (upstream's modem app leaves it
 * unhandled) and the first DNS server it carries goes to the firmware's resolver (siegsm/port/net.h);
 * and the SNDCP's segment size is capped.
 *
 * The PCO (3GPP TS 24.008 10.5.6) is a list of parameters after its first octet (the extension
 * bit and the configuration protocol). A parameter is a two-octet protocol identifier (IANA's
 * registry: 0x8021 IPCP, 0x000D the DNS server address, as the emulator's cell sends it) and a
 * length octet. The DNS servers come as that identifier (0x000D or 0x800D), or as the IPCP
 * protocol's primary and secondary name server options (0x81, 0x83), which is what networks
 * send. An answer can have the same servers in both forms, and 0.0.0.0 for one that isn't there.
 */
#include <stdbool.h>
#include <string.h>

#include <osmocom/core/linuxlist.h>
#include <osmocom/core/logging.h>
#include <osmocom/gprs/sm/sm_private.h>
#include <osmocom/gprs/sndcp/sndcp_private.h>

#include <siegsm/l23/osmo_l23_pdp.h>
#include <siegsm/port/net.h>

/* Weak: the mobile app links neither SM nor SNDCP. */
extern struct gprs_sm_ctx *g_sm_ctx __attribute__((weak));
extern struct gprs_sndcp_ctx *g_sndcp_ctx __attribute__((weak));

/* N201-U (TS 24.008 6.6.1: the longest information field of a UI frame) at 240 makes the SNDCP
 * split longer packets, for a cell that drops LLC frames over 251 bytes (the 3GPP default is 500
 * for the user SAPIs, and live networks' values are at least 270, so the cap costs only
 * segmentation there). The LLC's own N201-U stays: it bounds what is received, and networks send
 * segments up to the default. */
#define SIEGSM_N201_U 240u

/* True when addr is a server's: the answer's others are not looked at. */
static bool nameserver(const uint8_t *addr) {
	if (!(addr[0] | addr[1] | addr[2] | addr[3]))
		return false;
	int rc = siegsm_net_dns_server(addr);

	LOGP(DLGLOBAL, rc == 0 ? LOGL_NOTICE : LOGL_ERROR, "DNS server %u.%u.%u.%u from the PDP context%s\n",
	     addr[0], addr[1], addr[2], addr[3], rc == 0 ? "" : " could not be added");
	return true;
}

/* An IPCP packet (RFC 1332, 1661): code, identifier, a two-octet length that counts these four,
 * and the options. The network's servers come in a Configure-Ack or -Nak; a Configure-Reject only
 * repeats what was asked for. */
static bool ipcp(const uint8_t *packet, uint8_t len) {
	if (len < 4u || (packet[0] != 2u && packet[0] != 3u))
		return false;
	unsigned int length = (unsigned int)packet[2] << 8 | packet[3];

	if (length < 4u || length > len)
		return false;
	const uint8_t *opt = packet + 4;

	len = (uint8_t)(length - 4u);
	for (unsigned int i = 0; i + 2u <= len;) {
		if (opt[i + 1u] < 2u)
			break;
		if (i + opt[i + 1u] > len)
			break;
		if ((opt[i] == 0x81u || opt[i] == 0x83u) && opt[i + 1u] == 6u && nameserver(&opt[i + 2u]))
			return true;
		i += opt[i + 1u];
	}
	return false;
}

void osmo_l23_pco_dns(const uint8_t *pco, uint8_t len) {
	unsigned int i = 1; /* past the first octet */

	if (!pco || len < 1)
		return;
	while (i + 3u <= len) {
		uint16_t id = (uint16_t)(pco[i] << 8) | pco[i + 1u];
		uint8_t l = pco[i + 2u];

		if (i + 3u + l > len)
			break;
		if ((id == 0x000Du || id == 0x800Du) && l == 4u && nameserver(&pco[i + 3u]))
			return;
		if (id == 0x8021u && ipcp(&pco[i + 3u], l))
			return;
		i += 3u + l;
	}
}

/* Every active PDP context's PCO, when the TUN comes up. */
void osmo_l23_pdp_dns(void) {
	struct gprs_sm_ms *ms;

	if (!&g_sm_ctx || !g_sm_ctx)
		return;
	llist_for_each_entry(ms, &g_sm_ctx->ms_list, list) {
		for (unsigned int i = 0; i < ARRAY_SIZE(ms->pdp); i++) {
			if (ms->pdp[i] && ms->pdp[i]->pco_len)
				osmo_l23_pco_dns(ms->pdp[i]->pco, ms->pdp[i]->pco_len);
		}
	}
}

void osmo_l23_pdp_sndcp(void) {
	struct gprs_sndcp_mgmt_entity *snme;

	if (!&g_sndcp_ctx || !g_sndcp_ctx)
		return;
	llist_for_each_entry(snme, &g_sndcp_ctx->snme_list, list) {
		for (unsigned int i = 0; i < ARRAY_SIZE(snme->sne); i++) {
			if (snme->sne[i] && snme->sne[i]->n201_u > SIEGSM_N201_U)
				snme->sne[i]->n201_u = SIEGSM_N201_U;
		}
	}
}
