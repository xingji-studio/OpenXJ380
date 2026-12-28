#pragma once
// SPDX-License-Identifier: Apache-2.0
// Original fixed-storage cache; BSD design references and retained notices are
// recorded in REFERENCES.json and LWEXT4_BSD_NOTICE.txt. No upstream code is ported.

#include "native.h"
#include "performance.h"

namespace xjext4 {

// Clean copies only. The exclusive device owner must invalidate before EVERY
// attempted write, even if the device reports failure after writing some bytes.
// Only a fully successful backend write may publish its complete block copies.
// Transaction/recovery overlays belong above this cache. No allocation, dirty
// writeback, read-ahead, retained caller pointers or internal locking occurs.
struct ReadCache
{
    // A fresh import can validate 64 after-images plus inode/bitmap/directory
    // metadata. Keep those clean before-images resident through the complete
    // guard instead of rereading them after each sweep. All storage is owned
    // by the caller on the heap; invalidation and failure rules are unchanged.
    static constexpr unsigned kEntries = 128;
    static_assert(kEntries < 255, "LRU ranks must fit in uint8_t");
    uint8_t data[kEntries][4096];
    uint64_t blocks[kEntries];
    uint8_t rank[kEntries]; // Zero is invalid; valid ranks are exactly 1..N (MRU..LRU).

    // order[1..used] is the inverse of rank. Hits only move the entries
    // ahead of the referenced block. Hash collisions and stale hints fall
    // back to a full search, so neither can change the choice of victim.
    uint8_t order[kEntries + 1];
    uint8_t used;
    uint8_t hints[256];

    void reset()
    {
        for (unsigned i = 0; i < kEntries; ++i) rank[i] = 0;
        for (uint8_t &hint : hints) hint = 0;
        used = 0;
    }

    static unsigned bucket(uint64_t block)
    {
        return (block ^ (block >> 8) ^ (block >> 16)) & 255;
    }

    unsigned find(uint64_t block) const
    {
        unsigned slot = hints[bucket(block)];
        if (rank[slot] && blocks[slot] == block) return slot;
        for (unsigned i = 0; i < kEntries; ++i)
            if (rank[i] && blocks[i] == block) return i;
        return kEntries;
    }

    unsigned victim() const
    {
        if (used == kEntries) return order[used];
        unsigned slot = 0;
        while (rank[slot]) ++slot;
        return slot;
    }

    void discard(unsigned slot)
    {
        unsigned old = rank[slot];
        if (!old) return;
        rank[slot] = 0;
        for (unsigned i = old; i < used; ++i)
        {
            unsigned moved = order[i + 1];
            order[i] = moved;
            rank[moved] = i;
        }
        --used;
    }

    void touch(unsigned slot)
    {
        unsigned old = rank[slot];
        if (old == 1) return;
        if (!old) old = ++used;
        for (unsigned i = old; i > 1; --i)
        {
            unsigned moved = order[i - 1];
            order[i] = moved;
            rank[moved] = i;
        }
        order[1] = slot;
        rank[slot] = 1;
        hints[bucket(blocks[slot])] = slot;
    }

    void invalidate(uint64_t offset, Size length, uint32_t size)
    {
        if (!length) return;
        if (!size || length - 1 > ~uint64_t(0) - offset) { reset(); return; }
        uint64_t first = offset / size, last = (offset + length - 1) / size;
        for (unsigned i = 0; i < kEntries; ++i)
            if (rank[i] && blocks[i] >= first && blocks[i] <= last) discard(i);
    }

    // The exclusive caller has already invalidated the range and completed
    // its backend write. Remember those exact bytes without rereading them.
    // Partial/unaligned writes leave the range cold; never retain a caller's
    // pointer or install speculative transaction/recovery after-images here.
    void complete_write(uint64_t offset, const void *input, Size length, uint32_t size)
    {
        if (!input || !length || (size != 1024 && size != 2048 && size != 4096) ||
            offset % size || length % size || length - 1 > ~uint64_t(0) - offset) return;
        const auto *source = static_cast<const uint8_t *>(input);
        for (Size at = 0; at < length; at += size)
        {
            uint64_t block = (offset + at) / size;
            unsigned slot = find(block);
            if (slot == kEntries) slot = victim();
            discard(slot);
            for (Size i = 0; i < size; ++i) data[slot][i] = source[at + i];
            blocks[slot] = block;
            touch(slot);
        }
    }

    // Geometry and reader identity must stay fixed between resets. Larger or
    // crossing requests go directly to the backend without splitting its I/O.
    bool read(Reader reader, void *context, uint64_t limit, uint32_t size,
              uint64_t offset, void *output, Size length, Performance *performance = nullptr)
    {
        if (!reader || (!output && length) || offset > limit || length > limit - offset) return false;
        if (!length) return true;
        auto backend = [&](uint64_t position, void *data, Size bytes) -> bool
        {
            PerformanceScope measured(performance, &Performance::backend_read);
            return reader(context, position, data, bytes);
        };
        if ((size != 1024 && size != 2048 && size != 4096) || length > size - offset % size)
        {
            if (performance) ++performance->cache_bypasses;
            return backend(offset, output, length);
        }
        uint64_t block = offset / size;
        unsigned slot = find(block);
        if (slot == kEntries)
        {
            if (performance) ++performance->cache_misses;
            // Do not extend a legal partial read beyond the device's end.
            if (size > limit - block * size) return backend(offset, output, length);
            slot = victim();
            discard(slot);
            if (!backend(block * size, data[slot], size)) return false;
            blocks[slot] = block;
        }
        else if (performance) ++performance->cache_hits;
        touch(slot);
        auto *destination = static_cast<uint8_t *>(output);
        for (Size i = 0; i < length; ++i) destination[i] = data[slot][offset % size + i];
        return true;
    }
};

// Streaming file copies and journal writes evict frequently read directories
// and inode blocks from the transaction cache. Keep a separate copy of exact
// page reads on the system volume. The mount guard serializes use and the
// mount lease excludes overlapping mounts. As with the transaction cache,
// raw writes outside this filesystem must not target the mounted volume.
struct MountReadCache
{
    static constexpr unsigned kBytes = 4096;
    static constexpr unsigned kSlots = 1024;
    uint64_t tags[kSlots];
    uint8_t data[kSlots][kBytes];
    // The caller may modify its mapping during I/O. Stage misses privately
    // so a short read also leaves any colliding clean page intact.
    uint8_t fill[kBytes];
    // A private window for the last partial-page extent. Image loaders often
    // follow a whole-file read with smaller mappings of the same bytes.
    uint64_t tail_offset;
    Size tail_length;
    uint8_t tail[128 * 1024];

    void reset()
    {
        for (uint64_t &tag : tags) tag = 0;
        tail_length = 0;
    }

    static unsigned slot(uint64_t block)
    {
        return unsigned((block ^ (block / kSlots)) % kSlots);
    }

    bool read(Reader backend, void *context, uint64_t offset, void *output, Size length,
              uint64_t device_bytes = 0, uint64_t sector_bytes = 0)
    {
        if (length > kBytes && length <= sizeof(tail) && offset <= device_bytes && length <= device_bytes - offset &&
            sector_bytes >= 512 && sector_bytes <= kBytes && !(sector_bytes & (sector_bytes - 1)))
        {
            if (length <= tail_length && offset >= tail_offset && offset - tail_offset <= tail_length - length)
            {
                __builtin_memcpy(output, tail + (offset - tail_offset), length);
                return true;
            }
            // Leave whole-page streaming I/O alone. Read the same sectors as
            // the block layer's separate middle and tail requests in one pass.
            // Only publish requested bytes, never padding or caller memory.
            Size padded = (length + sector_bytes - 1) & ~(sector_bytes - 1);
            if (length % kBytes && !(offset % sector_bytes) && padded <= device_bytes - offset)
            {
                tail_length = 0;
                if (!backend(context, offset, tail, padded)) return false;
                tail_offset = offset;
                tail_length = length;
                __builtin_memcpy(output, tail, length);
                return true;
            }
        }
        if (length != kBytes || offset % kBytes) return backend(context, offset, output, length);
        uint64_t block = offset / kBytes;
        unsigned index = slot(block);
        if (tags[index] != block + 1)
        {
            if (!backend(context, offset, fill, kBytes)) return false;
            __builtin_memcpy(data[index], fill, kBytes);
            tags[index] = block + 1;
        }
        __builtin_memcpy(output, data[index], kBytes);
        return true;
    }

    void invalidate(uint64_t offset, Size length)
    {
        if (!length) return;
        tail_length = 0;
        if (length >= sizeof(data) || length - 1 > ~uint64_t(0) - offset) { reset(); return; }
        uint64_t last = (offset + length - 1) / kBytes;
        for (uint64_t block = offset / kBytes; block <= last; ++block)
        {
            unsigned index = slot(block);
            if (tags[index] == block + 1) tags[index] = 0;
        }
    }
};

} // namespace xjext4
