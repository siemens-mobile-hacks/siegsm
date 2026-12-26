/* SPDX-License-Identifier: MIT */
/* The names of networks (l23_names.c). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct osmocom_ms;
struct osmo_plmn_id;

/*
 * The name to show for a network: at most space - 1 bytes of UTF-8, "MCC-MNC" when no source has one.
 * lac: 0 when unknown. home: registered on the SIM's own network.
 */
void l23_network_name(const struct osmo_plmn_id *plmn, uint16_t lac, bool home, char *name,
        size_t space);

/* out's operator, name and provider, from its registration. imsi: the SIM's, up to 15 digits. */
struct l23_status;
void l23_network_names(const struct osmo_plmn_id *plmn, uint16_t lac, const char *imsi,
        struct l23_status *out);

/* The elements of an MM or GMM INFORMATION, for the network the phone is on. */
void l23_names_received(const uint8_t *ies, size_t len);

/* The SIM's files (l23_files.c). */
void l23_names_forget(void);
bool l23_names_wanted_spn(void);
bool l23_names_wanted_pnn(void);
bool l23_names_wanted_opl(void);
void l23_names_spn(unsigned record, unsigned count, const uint8_t *data, size_t n);
void l23_names_pnn(unsigned record, unsigned count, const uint8_t *data, size_t n);
void l23_names_opl(unsigned record, unsigned count, const uint8_t *data, size_t n);
void l23_names_cphs(unsigned record, unsigned count, const uint8_t *data, size_t n);
void l23_names_cphs_short(unsigned record, unsigned count, const uint8_t *data, size_t n);
