/* SPDX-License-Identifier: LicenseRef-CSSL-1.0 */
#pragma once
#include "PHY/defs_gNB.h"

bool nr_b210_calendar_live(void);
bool nr_b210_rx_valid(void);
bool nr_b210_idle_ul(int frame, int slot);
int64_t nr_b210_slot_mac_us(void);
bool nr_b210_slice_bounds(int *begin, int *end);
void nr_b210_save_trace(prach_item_t *p);
bool nr_b210_prach_only(void);
void nr_b210_set_prach_only(bool enabled);
void nr_run_inline_slot(processingData_L1tx_t *tx);
