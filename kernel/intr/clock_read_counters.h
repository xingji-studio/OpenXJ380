// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

// Static storage and bounded atomic probes only: record() may run from IRQs,
// inside existing spin locks, or recursively interrupt another recorder. Keys
// are never removed, so snapshots need no pointer reclamation or blocking lock.
class ClockReadCounters
{
public:
    static constexpr unsigned slots = 256;
    static constexpr unsigned maximum_probes = 16;
    struct Snapshot
    {
        uint64_t caller;
        uint64_t calls;
    };

private:
    struct alignas(64) Entry
    {
        uint64_t caller = 0;
        uint64_t calls = 0;
    };
    Entry entries[slots] = {};
    uint64_t dropped = 0;

public:
    void record(uint64_t caller)
    {
        if (caller == 0) return;
        unsigned bucket = unsigned((caller >> 4) ^ (caller >> 13) ^ (caller >> 23)) & (slots - 1);
        for (unsigned probe = 0; probe < maximum_probes; ++probe)
        {
            Entry &entry = entries[(bucket + probe) & (slots - 1)];
            uint64_t key = __atomic_load_n(&entry.caller, __ATOMIC_RELAXED);
            if (key == 0)
                __atomic_compare_exchange_n(&entry.caller, &key, caller, false,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED);
            // A failed CAS returns the winning key. Count the same caller's
            // concurrent first registration without losing either event.
            if (key == 0 || key == caller)
            {
                __atomic_fetch_add(&entry.calls, uint64_t(1), __ATOMIC_RELAXED);
                return;
            }
        }
        __atomic_fetch_add(&dropped, uint64_t(1), __ATOMIC_RELAXED);
    }

    Snapshot read(unsigned index) const
    {
        if (index >= slots) return {};
        const Entry &entry = entries[index];
        // A new key may briefly have zero calls. The next cumulative snapshot
        // includes its increment; snapshot rows are not one atomic epoch.
        uint64_t caller = __atomic_load_n(&entry.caller, __ATOMIC_RELAXED);
        // Do not combine an observed empty key with a concurrently registered
        // caller's count: a delta reader would consume unidentified events.
        if (!caller) return {};
        return {caller, __atomic_load_n(&entry.calls, __ATOMIC_RELAXED)};
    }

    uint64_t dropped_calls() const { return __atomic_load_n(&dropped, __ATOMIC_RELAXED); }
};
