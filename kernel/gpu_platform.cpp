#include <graphics/gpu_platform.h>

#include <cpu/regio.h>
#include <dlinker.h>
#include <fs/vfs/vfs.h>
#include <mm/hhdm.h>
#include <mm/page.h>
#include <pci/pci.h>
#include <proto.hpp>

#include <task/scheduler.h>

extern uint64_t nanoTime();

namespace {
// The kernel heap establishes this shared PML4 entry before process creation.
// Its first 2 GiB are reserved for heap growth; this aperture starts at 508 GiB.
// The firmware owns the HHDM's original PDPT and may densely map all of it.
constexpr uint64_t kMmioBase  = 0xffffc07f00000000ULL;
constexpr uint64_t kMmioBytes = 1ULL << 30;
uint64_t           mmio_cursor;
uint32_t           boot_display_ready;

bool can_run()
{
    return (get_rflags() & (1ULL << 9)) && scheduler_is_enabled();
}

bool map_failure(const char *reason, uint64_t address, uint64_t entry, int level)
{
    write_serial_fmt("gpu MMIO: map failed reason=%s virtual=%llx level=%d entry=%llx\n",
                     reason, address, level, entry);
    return false;
}

bool map_page(uint64_t address, uint64_t physical, uint64_t flags)
{
    auto    *root    = reinterpret_cast<uint64_t *>(get_kernel_pagedir()->table);
    auto    *current = reinterpret_cast<uint64_t *>(get_current_directory()->table);
    unsigned slot    = (address >> 39) & 511;
    // The heap's permanent upper-half root is shared by previously created address spaces.
    // Never create a new PML4 slot here: an older process would not inherit that mapping.
    uint64_t entry = __atomic_load_n(root + slot, __ATOMIC_ACQUIRE);
    if (!(entry & PTE_PRESENT) || (entry & PTE_HUGE) ||
        (__atomic_load_n(current + slot, __ATOMIC_ACQUIRE) & PTE_ADDR_MASK) != (entry & PTE_ADDR_MASK))
        return map_failure("unshared-root", address, entry, 4);
    auto *table = static_cast<uint64_t *>(phys_to_virt(entry & PTE_ADDR_MASK));
    for (int shift = 30; shift >= 21; shift -= 9)
    {
        uint64_t *link = table + ((address >> shift) & 511);
        entry          = __atomic_load_n(link, __ATOMIC_ACQUIRE);
        if (!entry)
        {
            uint64_t frame = alloc_frames(1);
            if (!frame) return map_failure("page-table-allocation", address, 0, shift == 30 ? 3 : 2);
            memset(phys_to_virt(frame), 0, 4096);
            uint64_t expected    = 0;
            uint64_t replacement = frame | PTE_PRESENT | PTE_WRITEABLE;
            if (__atomic_compare_exchange_n(link, &expected, replacement, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                entry = replacement;
            else
            {
                free_frames(frame, 1);
                entry = expected;
            }
        }
        if ((entry & (PTE_PRESENT | PTE_HUGE | PTE_USER)) != PTE_PRESENT)
            return map_failure("occupied-table", address, entry, shift == 30 ? 3 : 2);
        table = static_cast<uint64_t *>(phys_to_virt(entry & PTE_ADDR_MASK));
    }
    uint64_t expected = 0;
    // Never replace an existing leaf or split a huge mapping. Tables/aliases live until shutdown,
    // so concurrent bootstrap page-table snapshots cannot observe reclaimed storage.
    if (!__atomic_compare_exchange_n(table + ((address >> 12) & 511), &expected, physical | flags, false,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        return map_failure("occupied-leaf", address, expected, 1);
    return true;
}

uint64_t uncached_flags()
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0x277));
    uint64_t pat = (uint64_t(high) << 32) | low;
    for (unsigned index = 0; index < 8; ++index)
        if (((pat >> (index * 8)) & 0xff) == 0)
            return PTE_PRESENT | PTE_WRITEABLE | PTE_NO_EXECUTE | ((index & 1) ? 1ULL << 3 : 0) |
                   ((index & 2) ? 1ULL << 4 : 0) | ((index & 4) ? 1ULL << 7 : 0);
    return 0;
}
} // namespace

G2DStatus gpu_pci_device(uint32_t index, GpuPciDevice *device)
{
    if (!device) return G2D_INVALID;
    *device = {};
    for (uint32_t i = 0, found = 0; i < get_pci_num() && i < PCI_DEVICE_MAX; ++i)
    {
        pci_device_t *pci = pci_devices[i];
        if (!pci || (pci->class_code >> 16) != 3) continue;
        if (found++ != index) continue;
        device->vendor     = pci->vendor_id;
        device->device     = pci->device_id;
        device->segment    = pci->segment;
        device->bus        = pci->bus;
        device->slot       = pci->slot;
        device->function   = pci->func;
        device->revision   = pci->revision_id;
        device->class_code = pci->class_code;
        device->cookie     = pci;
        for (unsigned bar = 0; bar < 6; ++bar)
            device->bars[bar] = {pci->bars[bar].address, pci->bars[bar].size, pci->bars[bar].mmio ? 1U : 0U};
        return G2D_OK;
    }
    return G2D_INVALID;
}

uint32_t gpu_pci_read32(const GpuPciDevice *device, uint32_t offset)
{
    if (!device || !device->cookie || offset > 252 || (offset & 3)) return 0xffffffffU;
    auto *pci = static_cast<pci_device_t *>(device->cookie);
    return pci->op->read(pci->bus, pci->slot, pci->func, pci->segment, offset);
}

void gpu_pci_write32(const GpuPciDevice *device, uint32_t offset, uint32_t value)
{
    if (!device || !device->cookie || offset > 252 || (offset & 3)) return;
    auto *pci = static_cast<pci_device_t *>(device->cookie);
    pci->op->write(pci->bus, pci->slot, pci->func, pci->segment, offset, value);
}

G2DStatus gpu_mmio_map(const GpuPciDevice *device, uint32_t bar, uint64_t offset, uint64_t bytes, void **mapped)
{
    if (!mapped) return G2D_INVALID;
    *mapped = nullptr;
    if (!can_run()) return G2D_BAD_CONTEXT;
    if (!device || bar >= 6 || !bytes) return G2D_INVALID;
    const GpuPciBar &range = device->bars[bar];
    if (!range.memory || !range.address || range.address > PTE_ADDR_MASK || bytes > kMmioBytes ||
        offset > range.bytes || bytes > range.bytes - offset || offset > PTE_ADDR_MASK - range.address ||
        bytes - 1 > PTE_ADDR_MASK + 4095 - range.address - offset)
        return G2D_INVALID;
    uint64_t physical = range.address + offset;
    uint64_t bias     = physical & 4095;
    uint64_t span     = (bytes + bias + 4095) & ~4095ULL;
    if (span > kMmioBytes) return G2D_NO_MEMORY;
    uint64_t position = __atomic_load_n(&mmio_cursor, __ATOMIC_RELAXED);
    do
    {
        if (position > kMmioBytes - span) return G2D_NO_MEMORY;
    } while (!__atomic_compare_exchange_n(&mmio_cursor, &position, position + span, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
    uint64_t flags = uncached_flags();
    if (!flags) return G2D_UNSUPPORTED;
    for (uint64_t i = 0; i < span; i += 4096)
        if (!map_page(kMmioBase + position + i, (physical & ~4095ULL) + i, flags)) return G2D_NO_MEMORY;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *mapped = reinterpret_cast<void *>(kMmioBase + position + bias);
    return G2D_OK;
}

G2DStatus gpu_dma_allocate(uint64_t bytes, GpuDmaBuffer *buffer)
{
    if (!buffer) return G2D_INVALID;
    *buffer = {};
    if (!can_run()) return G2D_BAD_CONTEXT;
    if (!bytes || bytes > (1ULL << 30)) return G2D_INVALID;
    uint64_t pages    = (bytes + 4095) / 4096;
    uint64_t physical = alloc_frames_dma32((size_t)pages);
    if (!physical)
    {
        write_serial_fmt("gpu DMA: allocation failed bytes=%llu pages=%llu limit=32-bit\n", bytes, pages);
        return G2D_NO_MEMORY;
    }
    void *data = phys_to_virt(physical);
    memset(data, 0, (size_t)pages * 4096);
    *buffer = {physical, pages * 4096, data};
    return G2D_OK;
}

void gpu_dma_release(GpuDmaBuffer *buffer)
{
    if (!buffer || !buffer->data || !can_run()) return;
    free_frames(buffer->physical, (size_t)(buffer->bytes / 4096));
    *buffer = {};
}

uint64_t gpu_now_ns()
{
    return nanoTime();
}

void gpu_sleep_ns(uint64_t ns)
{
    scheduler_sleep_ns(ns);
}

uint32_t gpu_boot_display_ready()
{
    return __atomic_load_n(&boot_display_ready, __ATOMIC_ACQUIRE);
}

void gpu_boot_display_release()
{
    // GOP can use write-combining memory. Drain those final framebuffer writes
    // before another CPU observes permission to reprogram the primary adapter.
    __asm__ volatile("sfence" ::: "memory");
    __atomic_store_n(&boot_display_ready, 1U, __ATOMIC_RELEASE);
}

EXPORT_SYMBOL(gpu_pci_device);
EXPORT_SYMBOL(gpu_pci_read32);
EXPORT_SYMBOL(gpu_pci_write32);
EXPORT_SYMBOL(gpu_mmio_map);
EXPORT_SYMBOL(gpu_dma_allocate);
EXPORT_SYMBOL(gpu_dma_release);
EXPORT_SYMBOL(gpu_now_ns);
EXPORT_SYMBOL(gpu_sleep_ns);
EXPORT_SYMBOL(gpu_boot_display_ready);

// The vendor drivers read optional firmware from the system root.
EXPORT_SYMBOL(vfs_open);
EXPORT_SYMBOL(vfs_read);
EXPORT_SYMBOL(vfs_close);
