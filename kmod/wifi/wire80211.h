// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#if __has_include(<stddef.h>)
#include <stddef.h>
#endif

namespace wifi
{
inline constexpr size_t HEADER_80211 = 24;
inline constexpr size_t ETHERNET_HEADER = 14;
inline constexpr size_t ETHERNET_MTU = 1500;
inline constexpr size_t ETHERNET_MAX = ETHERNET_HEADER + ETHERNET_MTU;
inline constexpr uint16_t EAPOL_ETHERTYPE = 0x888e;

inline uint16_t get_le16(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
inline uint32_t get_le32(const uint8_t *p) { return uint32_t(get_le16(p)) | (uint32_t(get_le16(p + 2)) << 16); }
inline uint16_t get_be16(const uint8_t *p) { return (uint16_t(p[0]) << 8) | p[1]; }
inline void put_le16(uint8_t *p, uint16_t value) { p[0] = uint8_t(value); p[1] = uint8_t(value >> 8); }
inline void put_be16(uint8_t *p, uint16_t value) { p[0] = uint8_t(value >> 8); p[1] = uint8_t(value); }
inline bool same_mac(const uint8_t *left, const uint8_t *right) { return __builtin_memcmp(left, right, 6) == 0; }
}
