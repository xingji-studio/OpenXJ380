// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#if __STDC_HOSTED__
#include <stddef.h>
#endif

inline constexpr uint32_t LINUX_INVALID_ID = ~uint32_t{0};
inline constexpr uint32_t LINUX_OVERFLOW_ID = 65534;
inline constexpr size_t LINUX_ID_MAP_MAX_EXTENTS = 340;

struct LinuxKernelUid
{
    uint32_t value;
};

struct LinuxKernelGid
{
    uint32_t value;
};

struct LinuxIdRange
{
    uint32_t local;
    uint32_t kernel;
    uint32_t count;
};

// A view over immutable, validated storage owned by a user namespace. Ranges
// refer to canonical kernel IDs so a published map needs no parent traversal.
template <typename KernelId>
class LinuxIdMap
{
public:
    constexpr LinuxIdMap() = default;

    static constexpr LinuxIdMap initial()
    {
        return LinuxIdMap(&initial_range, 1);
    }

    // The caller owns and must retain the ranges for the lifetime of the map.
    // Publish the returned view only after validation and authorization.
    static constexpr bool validate(const LinuxIdRange *ranges, size_t count, LinuxIdMap &result)
    {
        if (!ranges || !count || count > LINUX_ID_MAP_MAX_EXTENTS) return false;
        for (size_t i = 0; i < count; ++i)
        {
            const LinuxIdRange &range = ranges[i];
            if (!range.count || range.count > LINUX_INVALID_ID - range.local ||
                range.count > LINUX_INVALID_ID - range.kernel)
                return false;
            for (size_t j = 0; j < i; ++j)
            {
                const LinuxIdRange &other = ranges[j];
                if (overlap(range.local, range.count, other.local, other.count) ||
                    overlap(range.kernel, range.count, other.kernel, other.count))
                    return false;
            }
        }
        result = LinuxIdMap(ranges, count);
        return true;
    }

    // Translate an entire parent-local range for nested namespace maps. A
    // request that straddles extents fails even if its first ID is mapped.
    constexpr KernelId to_kernel(uint32_t local, uint32_t count = 1) const
    {
        if (count)
        {
            for (size_t i = 0; i < count_; ++i)
            {
                const LinuxIdRange &range = ranges_[i];
                if (local < range.local) continue;
                uint32_t offset = local - range.local;
                if (offset < range.count && count <= range.count - offset)
                    return KernelId{range.kernel + offset};
            }
        }
        return KernelId{LINUX_INVALID_ID};
    }

    constexpr uint32_t from_kernel(KernelId id) const
    {
        for (size_t i = 0; i < count_; ++i)
        {
            const LinuxIdRange &range = ranges_[i];
            if (id.value >= range.kernel && id.value - range.kernel < range.count)
                return range.local + (id.value - range.kernel);
        }
        return LINUX_INVALID_ID;
    }

    constexpr uint32_t to_userspace(KernelId id) const
    {
        uint32_t local = from_kernel(id);
        return local == LINUX_INVALID_ID ? LINUX_OVERFLOW_ID : local;
    }

private:
    static constexpr LinuxIdRange initial_range{0, 0, LINUX_INVALID_ID};
    const LinuxIdRange *ranges_ = nullptr;
    size_t count_ = 0;

    constexpr LinuxIdMap(const LinuxIdRange *ranges, size_t count) : ranges_(ranges), count_(count) {}

    static constexpr bool overlap(uint32_t first, uint32_t first_count, uint32_t second, uint32_t second_count)
    {
        return first < second + second_count && second < first + first_count;
    }
};

inline constexpr auto linux_initial_uid_map = LinuxIdMap<LinuxKernelUid>::initial();
inline constexpr auto linux_initial_gid_map = LinuxIdMap<LinuxKernelGid>::initial();
