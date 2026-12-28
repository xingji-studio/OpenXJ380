#pragma once
// SPDX-License-Identifier: Apache-2.0

#include <stdint.h>

namespace xjext4 {
namespace detail {

struct Crc32cTable
{
    uint32_t entries[8][256];

    constexpr Crc32cTable() : entries{}
    {
        for (unsigned index = 0; index < 256; ++index)
        {
            uint32_t value = index;
            for (unsigned bit = 0; bit < 8; ++bit)
                value = (value >> 1) ^ ((value & 1U) ? 0x82f63b78U : 0);
            entries[0][index] = value;
        }
        // Slice n is the contribution of one byte followed by n zero bytes.
        for (unsigned slice = 1; slice < 8; ++slice)
        {
            for (unsigned index = 0; index < 256; ++index)
            {
                uint32_t value = entries[slice - 1][index];
                entries[slice][index] = (value >> 8) ^ entries[0][value & 0xffU];
            }
        }
    }
};

// Generate the byte transitions from the existing reflected Castagnoli
// polynomial. This immutable table needs no runtime initialization or CPU
// feature. Keep the caller's seed and omit the final complement, as ext4 and
// JBD2 require; callers may feed successive fields into the same checksum.
inline constexpr Crc32cTable kCrc32cTable{};

inline uint32_t crc32c_update(uint32_t seed, const uint8_t *bytes, __SIZE_TYPE__ length)
{
    const auto &table = kCrc32cTable.entries;
    // Fold the incoming state into the first four bytes in reflected order.
    // Byte loads also work for unaligned fields and near the end of a page.
    while (length >= 8)
    {
        seed ^= uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 | uint32_t(bytes[2]) << 16 | uint32_t(bytes[3]) << 24;
        seed = table[7][seed & 0xffU] ^ table[6][(seed >> 8) & 0xffU] ^
               table[5][(seed >> 16) & 0xffU] ^ table[4][seed >> 24] ^
               table[3][bytes[4]] ^ table[2][bytes[5]] ^ table[1][bytes[6]] ^ table[0][bytes[7]];
        bytes += 8;
        length -= 8;
    }
    for (__SIZE_TYPE__ index = 0; index < length; ++index)
        seed = (seed >> 8) ^ table[0][(seed ^ bytes[index]) & 0xffU];
    return seed;
}

} // namespace detail
} // namespace xjext4
