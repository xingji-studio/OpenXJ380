// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#if __has_include(<stddef.h>)
#include <stddef.h>
#endif

namespace wifi
{
struct DmaBuffer
{
    void *data;
    uint64_t physical;
    size_t bytes;
};

struct DmaAllocator
{
    void *context;
    // Coherent, contiguous memory. The allocator must obey both alignment and
    // the maximum DMA address; buffers remain owned until release is called.
    bool (*allocate)(void *, size_t bytes, size_t alignment, uint64_t max_address, DmaBuffer *);
    void (*release)(void *, DmaBuffer *);
};
}
