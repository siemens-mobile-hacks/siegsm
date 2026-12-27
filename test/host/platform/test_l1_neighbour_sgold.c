/* SPDX-License-Identifier: MIT */
/* The same rules with the SGOLD's l1_chip.h. */
#include "test_l1_neighbour.c"

enum l1hw_rf_chip l1hw_rf_chip(void) { return L1HW_RF_HD155155; }
bool l1hw_rf_dummy_by_driver(void) { return false; }
