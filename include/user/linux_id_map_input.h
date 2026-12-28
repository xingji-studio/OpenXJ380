// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "linux_id_map.h"

// The x86-64 proc input must fit in less than a base page. The caller owns
// both the input bytes and scratch storage throughout parsing and validation.
inline constexpr size_t LINUX_ID_MAP_INPUT_LIMIT = 4096;

struct LinuxIdMapInputRange
{
    uint32_t local;
    uint32_t parent;
    uint32_t count;
};

namespace linux_id_map_input_detail
{
inline bool field_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f';
}

inline void skip_field_space(const char *&cursor, const char *end)
{
    while (cursor != end && field_space(*cursor)) ++cursor;
}

inline bool read_decimal(const char *&cursor, const char *end, uint32_t &number)
{
    if (cursor == end || *cursor < '0' || *cursor > '9') return false;
    number = 0;
    do
    {
        uint32_t digit = uint32_t(*cursor - '0');
        if (number > (LINUX_INVALID_ID - digit) / 10u) return false;
        number = number * 10u + digit;
        ++cursor;
    } while (cursor != end && *cursor >= '0' && *cursor <= '9');
    return true;
}
}

// Parse syntax only: this does not authorize or publish a map. Newlines
// separate triples; the final triple may end at the explicit input boundary.
// Incomplete input, junk (including embedded NUL), and invalid ranges never
// yield a usable list. Cross-range overlap is checked when resolving the list.
inline bool linux_parse_id_map_input(const char *text, size_t length, LinuxIdMapInputRange *scratch,
                                     size_t capacity, size_t &count)
{
    using namespace linux_id_map_input_detail;
    count = 0;
    if (!text || !length || length >= LINUX_ID_MAP_INPUT_LIMIT || !scratch || !capacity) return false;
    const char *cursor = text;
    const char *end = text + length;
    size_t used = 0;
    while (cursor != end)
    {
        if (used == capacity || used == LINUX_ID_MAP_MAX_EXTENTS) return false;
        LinuxIdMapInputRange range{};
        skip_field_space(cursor, end);
        if (!read_decimal(cursor, end, range.local) || cursor == end || !field_space(*cursor)) return false;
        skip_field_space(cursor, end);
        if (!read_decimal(cursor, end, range.parent) || cursor == end || !field_space(*cursor)) return false;
        skip_field_space(cursor, end);
        if (!read_decimal(cursor, end, range.count) || !range.count || range.count > LINUX_INVALID_ID - range.local ||
            range.count > LINUX_INVALID_ID - range.parent)
            return false;
        skip_field_space(cursor, end);
        if (cursor != end && *cursor++ != '\n') return false;
        scratch[used++] = range;
    }
    count = used;
    return true;
}

// Resolve parent-local extents to canonical IDs. A range must be contained in
// one parent extent. Use fresh private scratch; result refers to it only on
// success. The caller separately enforces write authorization and publication.
template <typename KernelId>
inline bool linux_resolve_parent_id_map(const LinuxIdMap<KernelId> &parent, const LinuxIdMapInputRange *ranges,
                                        size_t count, LinuxIdRange *scratch, size_t capacity,
                                        LinuxIdMap<KernelId> &result)
{
    if (!ranges || !count || count > LINUX_ID_MAP_MAX_EXTENTS || !scratch || count > capacity) return false;
    for (size_t i = 0; i < count; ++i)
    {
        const LinuxIdMapInputRange &range = ranges[i];
        KernelId root = parent.to_kernel(range.parent, range.count);
        if (root.value == LINUX_INVALID_ID) return false;
        scratch[i] = {range.local, root.value, range.count};
    }
    return LinuxIdMap<KernelId>::validate(scratch, count, result);
}
