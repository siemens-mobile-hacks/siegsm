/* SPDX-License-Identifier: MIT */
/*
 * The RLC/MAC objects that live as long as the GPRS attach (the entity) or a TBF (its block
 * store) stay small, as patches/rlcmac-dl-ass-no-copy.patch and rlcmac-gprs-sns.patch make
 * them: at 124 KB and 115 KB they split the heap between a video's large blocks (doc/video.md,
 * "Memory"). Built into osmo_gprs_rlcmac, which sees the patched headers.
 */
#include <osmocom/gprs/rlcmac/gre.h>
#include <osmocom/gprs/rlcmac/rlc.h>

_Static_assert(sizeof(struct gprs_rlcmac_entity) <= 1024, "RLC/MAC entity over 1 KB");
_Static_assert(sizeof(struct gprs_rlcmac_rlc_block_store) <= 16384, "RLC block store over 16 KB");
