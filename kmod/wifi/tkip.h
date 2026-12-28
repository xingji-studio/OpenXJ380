// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "wire80211.h"

namespace wifi
{
inline constexpr size_t TKIP_GTK_BYTES = 32, TKIP_IV_BYTES = 8, TKIP_TRAILER_BYTES = 12;

// Only the group RX cipher of a CCMP-pairwise WPA2 association uses TKIP.
bool tkip_sequence(const uint8_t *iv, uint64_t &tsc);
bool tkip_decrypt_group(const uint8_t *gtk, const uint8_t *frame, size_t header, uint64_t tsc,
                        size_t payload_bytes, uint8_t *plain);
}
