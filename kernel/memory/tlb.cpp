// SPDX-License-Identifier: Apache-2.0
#include <apic/apic.h>
#include <cpu/regio.h>
#include <mm/memory.h>
#include <mm/tlb.h>
#include <proto.hpp>
#include <smp/smp.h>

// One request per source CPU avoids a global lock while waiting for remote
// acknowledgments. IRQs stay masked from source selection to completion, so a
// nested sender cannot overwrite its CPU's request. NMI handlers do not map.
struct alignas(64) TlbRequest
{
    uint64_t address;
    uint64_t sequence;
    uint32_t pages;
    uint64_t acknowledged[MAX_CPU_NUM];
};

static TlbRequest tlb_requests[MAX_CPU_NUM];

static uint64_t tlb_mask_interrupts()
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static void tlb_restore_interrupts(uint64_t flags)
{
    __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

static void tlb_pause()
{
    __asm__ volatile("pause" ::: "memory");
}

static void tlb_flush_pages(uint64_t address, uint32_t pages)
{
    for (uint32_t i = 0; i < pages; ++i)
        flush_tlb(address + i * PAGE_SIZE);
}

static void tlb_service_requests(size_t local, size_t count)
{
    for (size_t source = 0; source < count; ++source)
    {
        if (source == local) continue;
        TlbRequest &request = tlb_requests[source];
        uint64_t sequence = __atomic_load_n(&request.sequence, __ATOMIC_ACQUIRE);
        if (sequence == __atomic_load_n(&request.acknowledged[local], __ATOMIC_RELAXED)) continue;
        uint64_t address = __atomic_load_n(&request.address, __ATOMIC_RELAXED);
        uint32_t pages = __atomic_load_n(&request.pages, __ATOMIC_RELAXED);
        // PCID is disabled: a CPU currently using another CR3 has already
        // discarded its user translations, and a later CR3 load flushes again.
        // INVLPG unconditionally covers the currently active address space.
        tlb_flush_pages(address, pages);
        __atomic_store_n(&request.acknowledged[local], sequence, __ATOMIC_RELEASE);
    }
}

static void tlb_broadcast(size_t local, size_t count)
{
    // ICR access is local to this CPU and IRQs are masked. While waiting for
    // xAPIC delivery, also acknowledge peers initiating concurrent requests.
    while (lapic_read(LAPIC_REG_ICR0) & (1U << 12))
    {
        tlb_service_requests(local, count);
        tlb_pause();
    }
    // Fixed delivery, physical destination, all excluding self; the shorthand
    // ignores the xAPIC destination high register and works with x2APIC too.
    lapic_write(LAPIC_REG_ICR0, (3U << 18) | TLB_SHOOTDOWN_VECTOR);
}

extern "C" void tlb_shootdown_handler()
{
    PROCESSOR_INFO *cpu = get_current_cpu();
    size_t count = get_cpu_num();
    if (cpu != NULL && count <= MAX_CPU_NUM)
        tlb_service_requests(size_t(cpu - get_cpu(0)), count);
    send_eoi();
}

static void tlb_invalidate_batch(uint64_t address, uint32_t pages)
{
    uint64_t flags = tlb_mask_interrupts();
    tlb_flush_pages(address, pages);
    PROCESSOR_INFO *cpu = get_current_cpu();
    size_t count = get_cpu_num();
    if (cpu != NULL && count > 1 && count <= MAX_CPU_NUM)
    {
        size_t local = size_t(cpu - get_cpu(0));
        TlbRequest &request = tlb_requests[local];
        uint64_t sequence = __atomic_load_n(&request.sequence, __ATOMIC_RELAXED) + 1;
        __atomic_store_n(&request.address, address, __ATOMIC_RELAXED);
        __atomic_store_n(&request.pages, pages, __ATOMIC_RELAXED);
        __atomic_store_n(&request.sequence, sequence, __ATOMIC_RELEASE);
        tlb_broadcast(local, count);
        for (size_t target = 0; target < count; ++target)
        {
            // A booting CPU with no current task cannot have user translations.
            if (target == local || __atomic_load_n(&get_cpu(target)->current_task, __ATOMIC_ACQUIRE) == NULL)
                continue;
            while (__atomic_load_n(&request.acknowledged[target], __ATOMIC_ACQUIRE) != sequence)
            {
                // Both senders can have IRQs masked. Service their requests
                // directly rather than deadlocking while awaiting each other.
                tlb_service_requests(local, count);
                tlb_pause();
            }
        }
    }
    tlb_restore_interrupts(flags);
}

void tlb_invalidate_user_page(uint64_t address)
{
    tlb_invalidate_batch(address, 1);
}

void tlb_invalidate_user_range(uint64_t address, uint32_t pages)
{
    while (pages)
    {
        uint32_t count = pages < TLB_BATCH_PAGES ? pages : TLB_BATCH_PAGES;
        tlb_invalidate_batch(address, count);
        address += count * PAGE_SIZE;
        pages -= count;
    }
}
