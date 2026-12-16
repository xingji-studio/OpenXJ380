// SPDX-License-Identifier: Apache-2.0
#include <mm/shared_frame.h>
#include <cpu/lock.h>
#include <krlibc.h>
#include <mm/page.h>
#include <proto.hpp>
#include <errno.h>

namespace
{
struct SharedFrame
{
    uint64_t physical;
    uint64_t references;
    SharedFrame *next;
    shared_frame_writeback_t writeback;
    void *context;
};

// GPU staging buffers and file-backed mappings can keep thousands of frames
// live. Spread page numbers out to keep lookups short with IRQs masked.
// Several Electron images can each contribute tens of thousands of pages.
constexpr size_t bucket_count = 65536;
SharedFrame *buckets[bucket_count];
spin_t registry_lock = SPIN_INIT;

size_t bucket_index(uint64_t physical)
{
    return (physical / PAGE_SIZE) % bucket_count;
}

SharedFrame **find(uint64_t physical)
{
    SharedFrame **cursor = &buckets[bucket_index(physical)];
    while (*cursor && (*cursor)->physical != physical) cursor = &(*cursor)->next;
    return cursor;
}
}

uint64_t shared_frame_allocate()
{
    uint64_t physical = alloc_frames(1);
    if (!physical) return 0;
    memset(phys_to_virt(physical), 0, PAGE_SIZE);
    if (shared_frame_adopt(physical)) return physical;
    free_frame(physical);
    return 0;
}

bool shared_frame_adopt(uint64_t physical)
{
    auto *entry = static_cast<SharedFrame *>(malloc(sizeof(SharedFrame)));
    if (!entry) return false;
    entry->physical = physical;
    entry->references = 1;
    entry->writeback = NULL;
    entry->context = NULL;
    // The allocator owns the physical address exclusively until final release.
    // Publishing a fresh frame only needs to link it into the bucket.
    SharedFrame *&bucket = buckets[bucket_index(physical)];
    spin_lock(&registry_lock);
    entry->next = bucket;
    bucket = entry;
    spin_unlock(&registry_lock);
    return true;
}

bool shared_frame_retain(uint64_t physical)
{
    spin_lock(&registry_lock);
    SharedFrame *entry = *find(physical);
    bool retained = entry && entry->references != __UINT64_MAX__;
    if (retained) ++entry->references;
    spin_unlock(&registry_lock);
    return retained;
}

void shared_frame_release(uint64_t physical)
{
    SharedFrame *retired = NULL;
    spin_lock(&registry_lock);
    SharedFrame **slot = find(physical);
    if (*slot && --(*slot)->references == 0)
    {
        retired = *slot;
        *slot = retired->next;
    }
    spin_unlock(&registry_lock);
    // Reclamation can enter the allocator; never do it under the registry lock.
    if (retired)
    {
        free_frame(retired->physical);
        free(retired);
    }
}

uint64_t shared_frame_references(uint64_t physical)
{
    spin_lock(&registry_lock);
    SharedFrame *entry = *find(physical);
    uint64_t references = entry ? entry->references : 0;
    spin_unlock(&registry_lock);
    return references;
}

bool shared_frame_set_writeback(uint64_t physical, shared_frame_writeback_t writeback, void *context)
{
    spin_lock(&registry_lock);
    SharedFrame *entry = *find(physical);
    bool accepted = entry && entry->references == 1 && !entry->writeback && writeback;
    if (accepted)
    {
        entry->writeback = writeback;
        entry->context = context;
    }
    spin_unlock(&registry_lock);
    return accepted;
}

int shared_frame_writeback(uint64_t physical)
{
    shared_frame_writeback_t writeback = NULL;
    void *context = NULL;
    spin_lock(&registry_lock);
    SharedFrame *entry = *find(physical);
    int error = !entry ? -EINVAL : !entry->writeback ? -EOPNOTSUPP :
                entry->references == __UINT64_MAX__ ? -EOVERFLOW : 0;
    if (!error)
    {
        ++entry->references;
        writeback = entry->writeback;
        context = entry->context;
    }
    spin_unlock(&registry_lock);
    if (error) return error;
    // The backing can perform blocking I/O. Its ordinary cache reference and
    // our temporary reference protect callback metadata through concurrent unmap.
    error = writeback(context, physical);
    shared_frame_release(physical);
    return error;
}
