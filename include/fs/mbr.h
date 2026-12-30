#pragma once
// SPDX-License-Identifier: Apache-2.0
// Strict profile for native primary-partition edits and bound BIOS roots.
// The older, tolerant data-volume enumerator remains separate.
#include <stdint.h>

namespace xjmbr {
constexpr unsigned Entries    = 4;
constexpr uint64_t MaxSectors = 1ULL << 32;

inline uint32_t read32(const uint8_t *p)
{
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

inline const uint8_t *slot(const uint8_t *sector, unsigned i)
{
    return sector + 446 + 16 * i;
}

// Old DOS disks can start at cylinder boundaries (for example LBA 63).
// Round inward only, keeping the ESP MiB-aligned and the ext4 size a
// multiple of 4 KiB. No unselected sector can become part of either volume.
inline uint64_t install_first(uint64_t first)
{
    return (first + 2047) & ~uint64_t(2047);
}

inline uint64_t install_end(uint64_t end)
{
    return end & ~uint64_t(7);
}

inline bool valid(const uint8_t *sector, uint64_t sectors)
{
    if (!sector || sectors < 4096 || sectors > MaxSectors || sector[510] != 0x55 || sector[511] != 0xaa) return false;
    // Reject a superfloppy BPB, even if its boot program happens to end
    // before the four slots. 55 AA alone cannot distinguish it from an MBR.
    if (sector[0] == 0xeb || sector[0] == 0xe9)
    {
        if ((!sector[11] && (sector[12] == 2 || sector[12] == 4 || sector[12] == 8 || sector[12] == 16) && sector[13] &&
             !(sector[13] & (sector[13] - 1)) && (sector[16] == 1 || sector[16] == 2)) ||
            (read32(sector + 3) == 0x5346544e && read32(sector + 7) == 0x20202020) || // NTFS
            (read32(sector + 3) == 0x41465845 && read32(sector + 7) == 0x20202054))   // EXFAT
            return false;
    }
    unsigned active = 0;
    for (unsigned i = 0; i < Entries; ++i)
    {
        const auto *p = slot(sector, i);
        if (!p[4])
        {
            for (unsigned k = 0; k < 16; ++k)
                if (p[k]) return false;
            continue;
        }
        if (p[4] == 5 || p[4] == 0x0f || p[4] == 0x85 || p[4] == 0xee || p[4] == 0x42 || (p[0] && p[0] != 0x80) ||
            (p[0] && ++active > 1))
            return false;
        const uint64_t first = read32(p + 8), count = read32(p + 12);
        if (!first || !count || first + count > sectors) return false;
        for (unsigned j = 0; j < i; ++j)
        {
            const auto *other = slot(sector, j);
            uint64_t    start = read32(other + 8);
            if (other[4] && first < start + read32(other + 12) && start < first + count) return false;
        }
    }
    return true;
}
} // namespace xjmbr
