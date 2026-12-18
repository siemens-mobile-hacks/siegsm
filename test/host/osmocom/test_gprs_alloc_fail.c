/* SPDX-License-Identifier: MIT */
/* The GPRS stack without memory (patches/rlcmac-alloc-fail.patch, llc-alloc-fail.patch): talloc's
 * memory limit makes the requests fail, and each layer must drop the block, the TBF or the frame,
 * leave nothing behind, and work again once the limit is gone.
 *
 *   test_gprs_alloc_fail ul-tbf|dl-tbf|ctrl-block|llc
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <osmocom/core/application.h>
#include <osmocom/core/logging.h>
#include <osmocom/core/msgb.h>
#include <osmocom/core/talloc.h>
#include <osmocom/core/utils.h>
#include <osmocom/gprs/llc/llc.h>
#include <osmocom/gprs/llc/llc_prim.h>
#include <osmocom/gprs/llc/llc_private.h>
#include <osmocom/gprs/rlcmac/gre.h>
#include <osmocom/gprs/rlcmac/rlcmac.h>
#include <osmocom/gprs/rlcmac/rlcmac_prim.h>
#include <osmocom/gprs/rlcmac/rlcmac_private.h>
#include <osmocom/gprs/rlcmac/tbf_dl.h>
#include <osmocom/gprs/rlcmac/types.h>

#define TLLI 0x782f1988u
#define TS 7u

extern void *tall_msgb_ctx;

/* What rlcmac-packet-access.patch and rlcmac-packet-page.patch ask of the mobile app. */
bool osmo_l23_packet_page(const Packet_Paging_Request_t *req) {
	(void)req;
	return false;
}

bool osmo_l23_packet_access_blocked(void) {
	return false;
}

int osmo_l23_packet_capability(MS_RA_capability_value_t *cap) {
	(void)cap;
	return -ENOTSUP;
}

static const uint8_t llc_frame[] = {0x01, 0xc0, 0x00, 0x08, 0x01, 0x01, 0xd5, 0x71, 0x00, 0x00};
static unsigned rach_reqs, llc_downs;

static int rlcmac_up(struct osmo_gprs_rlcmac_prim *prim, void *data) {
	(void)prim;
	(void)data;
	return 0;
}

static int rlcmac_down(struct osmo_gprs_rlcmac_prim *prim, void *data) {
	(void)data;
	if (OSMO_PRIM_HDR(&prim->oph) == OSMO_PRIM(OSMO_GPRS_RLCMAC_L1CTL_RACH, PRIM_OP_REQUEST))
		rach_reqs++;
	return 0;
}

static int llc_up(struct osmo_gprs_llc_prim *prim, void *data) {
	(void)prim;
	(void)data;
	return 0;
}

static int llc_down(struct osmo_gprs_llc_prim *prim, void *data) {
	(void)data;
	if (prim->oph.sap == OSMO_GPRS_LLC_SAP_GRR)
		llc_downs++;
	msgb_free(prim->oph.msg);
	return 1;
}

static const struct log_info_cat cats[] = {
	{.name = "DGPRS", .enabled = 1, .loglevel = LOGL_NOTICE},
};
static const struct log_info log_info = {.cat = cats, .num_cat = ARRAY_SIZE(cats)};

static void rlcmac_start(void) {
	struct osmo_gprs_rlcmac_prim *prim;

	for (int c = 0; c < _OSMO_GPRS_RLCMAC_LOGC_MAX; c++)
		osmo_gprs_rlcmac_set_log_cat(c, 0);
	OSMO_ASSERT(osmo_gprs_rlcmac_init(OSMO_GPRS_RLCMAC_LOCATION_MS) == 0);
	osmo_gprs_rlcmac_prim_set_up_cb(rlcmac_up, NULL);
	osmo_gprs_rlcmac_prim_set_down_cb(rlcmac_down, NULL);
	prim = osmo_gprs_rlcmac_prim_alloc_gmmrr_assign_req(0xffffffffu, TLLI);
	OSMO_ASSERT(osmo_gprs_rlcmac_prim_upper_down(prim) == 0);
}

static int llc_to_rlcmac(void) {
	struct osmo_gprs_rlcmac_prim *prim =
		osmo_gprs_rlcmac_prim_alloc_grr_unitdata_req(TLLI, (uint8_t *)llc_frame, sizeof(llc_frame));

	prim->grr.unitdata_req.sapi = OSMO_GPRS_RLCMAC_LLC_SAPI_GMM;
	prim->grr.unitdata_req.radio_prio = 1;
	return osmo_gprs_rlcmac_prim_upper_down(prim);
}

/* The 14 KB block store is refused: no TBF and no access, nothing of it left; then the frame
 * that comes next gets its TBF. */
static int ul_tbf(void) {
	size_t base = talloc_total_size(g_rlcmac_ctx);

	talloc_set_memlimit(g_rlcmac_ctx, base + 4096);
	int rc = llc_to_rlcmac();
	OSMO_ASSERT(rc == -ENOMEM);
	OSMO_ASSERT(rach_reqs == 0);
	OSMO_ASSERT(!gprs_rlcmac_find_entity_by_tlli(TLLI)->ul_tbf);
	OSMO_ASSERT(talloc_total_size(g_rlcmac_ctx) == base);
	talloc_set_memlimit(g_rlcmac_ctx, 0);
	OSMO_ASSERT(llc_to_rlcmac() == 0);
	OSMO_ASSERT(rach_reqs == 1 && gprs_rlcmac_find_entity_by_tlli(TLLI)->ul_tbf);
	printf("PASS: no memory for the UL TBF: refused, nothing left, the next frame gets one\n");
	return 0;
}

static int dl_tbf(void) {
	struct gprs_rlcmac_entity *gre = gprs_rlcmac_find_entity_by_tlli(TLLI);
	size_t base = talloc_total_size(g_rlcmac_ctx);

	talloc_set_memlimit(g_rlcmac_ctx, base + 4096);
	OSMO_ASSERT(gprs_rlcmac_dl_tbf_alloc(gre) == NULL);
	OSMO_ASSERT(talloc_total_size(g_rlcmac_ctx) == base);
	talloc_set_memlimit(g_rlcmac_ctx, 0);
	struct gprs_rlcmac_dl_tbf *tbf = gprs_rlcmac_dl_tbf_alloc(gre);
	OSMO_ASSERT(tbf && tbf->blkst && tbf->dlw);
	printf("PASS: no memory for the DL TBF: refused, nothing left, then made\n");
	return 0;
}

/* A PACKET DOWNLINK DUMMY CONTROL BLOCK (CS-1: MAC header, message type 0x25, page mode). */
static int ctrl_block(void) {
	uint8_t block[23];
	struct osmo_gprs_rlcmac_prim *prim;
	size_t base = talloc_total_size(g_rlcmac_ctx);

	memset(block, 0x2b, sizeof(block));
	block[0] = 0x47;
	block[1] = 0x94;
	talloc_set_memlimit(g_rlcmac_ctx, base + 4096);
	prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, 4, 0, 0, 0, block, sizeof(block));
	OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == -ENOMEM);
	OSMO_ASSERT(talloc_total_size(g_rlcmac_ctx) == base);
	talloc_set_memlimit(g_rlcmac_ctx, 0);
	prim = osmo_gprs_rlcmac_prim_alloc_l1ctl_pdch_data_ind(TS, 8, 0, 0, 0, block, sizeof(block));
	OSMO_ASSERT(osmo_gprs_rlcmac_prim_lower_up(prim) == 0);
	OSMO_ASSERT(talloc_total_size(g_rlcmac_ctx) == base);
	printf("PASS: no memory to decode a control block: dropped, nothing left, then decoded\n");
	return 0;
}

/* LLC: the primitive allocators answer NULL, a frame that cannot be had is not sent. */
static int llc(void) {
	static const uint8_t l3[] = {0x08, 0x01, 0x02, 0x03};
	struct osmo_gprs_llc_prim *prim;

	for (int c = 0; c < _OSMO_GPRS_LLC_LOGC_MAX; c++)
		osmo_gprs_llc_set_log_cat(c, 0);
	OSMO_ASSERT(osmo_gprs_llc_init(OSMO_GPRS_LLC_LOCATION_MS, NULL) == 0);
	osmo_gprs_llc_prim_set_up_cb(llc_up, NULL);
	osmo_gprs_llc_prim_set_down_cb(llc_down, NULL);
	talloc_set_memlimit(tall_msgb_ctx, talloc_total_size(tall_msgb_ctx) + 1024);
	OSMO_ASSERT(gprs_llc_prim_alloc_grr_unitdata_req(TLLI, NULL, 4096 - sizeof(prim)) == NULL);
	OSMO_ASSERT(osmo_gprs_llc_prim_alloc_ll_unitdata_req(TLLI, OSMO_GPRS_LLC_SAPI_GMM, NULL, 2048) == NULL);
	OSMO_ASSERT(osmo_gprs_llc_prim_alloc_llgmm_reset_req(TLLI) != NULL);

	/* The unknown TLLI's LLME is refused: the request is dropped. */
	prim = osmo_gprs_llc_prim_alloc_ll_unitdata_req(TLLI, OSMO_GPRS_LLC_SAPI_GMM, (uint8_t *)l3, sizeof(l3));
	talloc_set_memlimit(g_llc_ctx, talloc_total_size(g_llc_ctx) + 1024);
	OSMO_ASSERT(osmo_gprs_llc_prim_upper_down(prim) == -ENOMEM);
	OSMO_ASSERT(!gprs_llc_find_llme_by_tlli(TLLI) && llc_downs == 0);
	talloc_set_memlimit(g_llc_ctx, 0);

	/* The request fits; the 4 KiB frame it becomes does not. */
	talloc_set_memlimit(tall_msgb_ctx, 0);
	prim = osmo_gprs_llc_prim_alloc_ll_unitdata_req(TLLI, OSMO_GPRS_LLC_SAPI_GMM, (uint8_t *)l3, sizeof(l3));
	talloc_set_memlimit(tall_msgb_ctx, talloc_total_size(tall_msgb_ctx) + 1024);
	OSMO_ASSERT(osmo_gprs_llc_prim_upper_down(prim) == -ENOMEM);
	OSMO_ASSERT(llc_downs == 0);
	talloc_set_memlimit(tall_msgb_ctx, 0);
	prim = osmo_gprs_llc_prim_alloc_ll_unitdata_req(TLLI, OSMO_GPRS_LLC_SAPI_GMM, (uint8_t *)l3, sizeof(l3));
	OSMO_ASSERT(osmo_gprs_llc_prim_upper_down(prim) == 0);
	OSMO_ASSERT(llc_downs == 1);
	printf("PASS: no memory for an LLC primitive, LLME or frame: NULL and -ENOMEM, then sent\n");
	return 0;
}

int main(int argc, char **argv) {
	void *ctx = talloc_named_const(NULL, 1, "gprs_alloc_fail");

	osmo_init_logging2(ctx, &log_info);
	msgb_talloc_ctx_init(ctx, 0);
	if (argc == 2 && !strcmp(argv[1], "llc"))
		return llc();
	rlcmac_start();
	if (argc == 2 && !strcmp(argv[1], "ul-tbf"))
		return ul_tbf();
	if (argc == 2 && !strcmp(argv[1], "dl-tbf"))
		return dl_tbf();
	if (argc == 2 && !strcmp(argv[1], "ctrl-block"))
		return ctrl_block();
	fprintf(stderr, "usage: test_gprs_alloc_fail ul-tbf|dl-tbf|ctrl-block|llc\n");
	return 2;
}
