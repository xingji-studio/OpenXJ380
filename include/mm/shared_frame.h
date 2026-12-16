// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

// A shared frame owns one ordinary allocator reference. File backings and user
// PTEs hold separate registry references; only the last registry release frees
// the allocator reference. This avoids changing the allocator's legacy counters.
uint64_t shared_frame_allocate();
// Transfer an exclusively owned, previously unregistered 4 KiB frame to
// the registry. On failure the caller retains its allocator reference.
bool shared_frame_adopt(uint64_t physical);
bool shared_frame_retain(uint64_t physical);
void shared_frame_release(uint64_t physical);
uint64_t shared_frame_references(uint64_t physical);

using shared_frame_writeback_t = int (*)(void *context, uint64_t physical);
// A backing registers its callback before publishing any additional reference.
// Callers of writeback must already own a frame reference. The callback runs
// outside the registry lock with an additional reference retained until return.
bool shared_frame_set_writeback(uint64_t physical, shared_frame_writeback_t writeback, void *context);
int shared_frame_writeback(uint64_t physical);
