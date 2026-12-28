// SPDX-License-Identifier: Apache-2.0
// VMXNET3 revision 1 / UPT 1. One TX/RX queue pair, no offloads, polled completions.
#include "../pci_ethernet.h"

namespace {
constexpr unsigned Count = 64, Buffer = 2048;
constexpr uint32_t Generation = 1U << 31, TxGeneration = 1U << 14;
constexpr uint32_t Activate = 0xcafe0000, Quiesce = 0xcafe0001, Reset = 0xcafe0002;
constexpr unsigned TxDoorbell = 0x600, RxDoorbell = 0x800, BodyDoorbell = 0xa00;

// Reserved areas include optional filters, per-queue statistics and command data.
// Keep the device-writable fields separate from software cursors and pointers.
struct Shared
{
    uint32_t magic, size, version, guest, revisions, upt;
    uint64_t features, privateData, queues;
    uint32_t privateSize, queueBytes, mtu;
    uint16_t maxFragments;
    uint8_t  txCount, rxCount;
    uint32_t reserved[4];
    uint8_t  autoMask, interrupts, eventIndex, moderation[25];
    uint32_t mask, padding[2], rxMode;
    uint32_t filters[131], optional[12], events, command[5];
};

struct Queue
{
    uint32_t control[4];
    uint64_t first, second, completions, privateData, extra;
    uint32_t firstSize, secondSize, completionSize, privateSize;
    uint8_t  interrupt, reserved[7];
    uint32_t stopped, error;
    uint8_t  statsAndPadding[168];
};
static_assert(sizeof(Shared) == 720 && __builtin_offsetof(Shared, events) == 696);
static_assert(sizeof(Queue) == 256 && __builtin_offsetof(Queue, stopped) == 80);

struct Request
{
    uint64_t address;
    uint32_t control, flags;
};

struct Completion
{
    uint32_t index, hash, length, status;
};

struct Cursor
{
    unsigned slot;
    uint32_t generation;

    void advance(unsigned size, uint32_t bit)
    {
        if (++slot == size)
        {
            slot        = 0;
            generation ^= bit;
        }
    }
};

struct Adapter
{
    Shared shared;
    alignas(128) Queue tx, rx;
    alignas(512) Request txRing[Count], rxRing[2][Count];
    Completion         txDone[Count], rxDone[2 * Count];
    uint8_t            txHeaders[Count][128];
    uint8_t            txData[Count][Buffer], rxData[2][Count][Buffer];
    volatile uint32_t *notify, *registers;
    Cursor             txPost, txRead, rxPost[2], rxRead;
    unsigned           outstanding;
    uint8_t            mac[6];
};
constexpr unsigned Pages = (sizeof(Adapter) + PAGE_SIZE - 1) / PAGE_SIZE;

uint64_t physical(void *address)
{
    return (uintptr_t)virt_to_phys((uintptr_t)address);
}

void notify(Adapter *a, unsigned offset, uint32_t value)
{
    // On x86 the descriptor stores must precede the uncached MMIO doorbell.
    __atomic_thread_fence(__ATOMIC_RELEASE);
    a->notify[offset / 4] = value;
}

uint32_t command(Adapter *a, uint32_t value)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    a->registers[0x20 / 4] = value;
    return a->registers[0x20 / 4];
}

bool complete(const Completion &entry, const Cursor &cursor)
{
    return (__atomic_load_n(&entry.status, __ATOMIC_ACQUIRE) & Generation) == cursor.generation;
}

int send(void *opaque, void *frame, uint32_t length)
{
    auto *a = static_cast<Adapter *>(opaque);
    if (length < 14 || length > 1518) return -EMSGSIZE;
    // Each TX request asks for a completion and owns a dedicated bounce buffer.
    while (a->outstanding && complete(a->txDone[a->txRead.slot], a->txRead))
    {
        a->txRead.advance(Count, Generation);
        --a->outstanding;
    }
    if (a->outstanding >= Count - 1) return -ENOBUFS;
    unsigned i = a->txPost.slot;
    memcpy(a->txData[i], frame, length);
    auto &request   = a->txRing[i];
    request.address = physical(a->txData[i]);
    request.flags   = (1U << 12) | (1U << 13); // End of packet and completion request.
    __atomic_store_n(&request.control, length | a->txPost.generation, __ATOMIC_RELEASE);
    ++a->outstanding;
    a->txPost.advance(Count, TxGeneration);
    notify(a, TxDoorbell, a->txPost.slot);
    return length;
}

// Leave one descriptor empty in each producer ring. Publish generation last.
void post_rx(Adapter *a, unsigned ring)
{
    auto &cursor     = a->rxPost[ring];
    auto &request    = a->rxRing[ring][cursor.slot];
    request.address  = physical(a->rxData[ring][cursor.slot]);
    uint32_t control = Buffer | (ring << 14) | cursor.generation;
    __atomic_store_n(&request.control, control, __ATOMIC_RELEASE);
    cursor.advance(Count, Generation);
}

int receive(void *opaque, void *frame, uint32_t capacity)
{
    auto *a = static_cast<Adapter *>(opaque);
    for (unsigned n = 0; n < 2 * Count; ++n)
    {
        auto &entry = a->rxDone[a->rxRead.slot];
        if (!complete(entry, a->rxRead)) break;
        unsigned id = entry.index, index = id & 0xfff, ring = (id >> 16) & 0x3ff;
        unsigned bytes = entry.length & 0x3fff;
        // With MTU 1500 the head buffer holds the entire frame. Recycle error
        // and fragment completions without presenting partial frames to lwIP.
        bool ok = ring == 0 && index < Count && (id & 0xc000) == 0xc000 && !(entry.length & 0x4000) && bytes >= 14 &&
                  bytes <= Buffer && bytes <= capacity;
        if (ok) memcpy(frame, a->rxData[0][index], bytes);
        a->rxRead.advance(2 * Count, Generation);
        if (ring < 2 && index < Count)
        {
            post_rx(a, ring);
            notify(a, ring ? BodyDoorbell : RxDoorbell, a->rxPost[ring].slot);
        }
        if (ok) return bytes;
    }
    return 0;
}

void configure(Adapter *a)
{
    auto &s   = a->shared;
    s.magic   = 0xbabefee1;
    s.size    = sizeof(s);
    s.version = s.revisions = s.upt = 1;
    s.guest                         = 2; // 64-bit, unspecified OS.
    s.queues                        = physical(&a->tx);
    s.queueBytes                    = 2 * sizeof(Queue);
    s.mtu                           = 1500;
    s.maxFragments = s.txCount = s.rxCount = 1;
    s.interrupts = s.mask = 1;
    s.rxMode              = 1 | 4 | 8; // Unicast, broadcast and all multicast.
    a->tx.first           = physical(a->txRing);
    a->tx.second          = physical(a->txHeaders);
    a->tx.completions     = physical(a->txDone);
    a->tx.firstSize = a->tx.secondSize = a->tx.completionSize = Count;
    a->rx.first                                               = physical(a->rxRing[0]);
    a->rx.second                                              = physical(a->rxRing[1]);
    a->rx.completions                                         = physical(a->rxDone);
    a->rx.firstSize = a->rx.secondSize = Count;
    a->rx.completionSize               = 2 * Count;
    a->txPost.generation               = TxGeneration;
    a->txRead.generation = a->rxRead.generation = Generation;
    for (unsigned ring = 0; ring < 2; ++ring)
    {
        a->rxPost[ring].generation = Generation;
        for (unsigned i = 0; i < Count - 1; ++i)
            post_rx(a, ring);
    }
}

int attach(pci_device_t *pci)
{
    for (unsigned i = 0; i < 2; ++i)
    {
        const auto &bar = pci->bars[i];
        if (!bar.mmio || !bar.address || bar.size < 0x1000) return -ENODEV;
    }
    uint64_t base = alloc_frames(Pages);
    if (!base) return -ENOMEM;
    auto *a = static_cast<Adapter *>(phys_to_virt(base));
    memset(a, 0, sizeof(*a));
    ethernet::enable(pci, PCI_COMMAND_MEMORY);
    a->notify  = static_cast<volatile uint32_t *>(phys_to_virt(pci->bars[0].address));
    auto *regs = a->registers = static_cast<volatile uint32_t *>(phys_to_virt(pci->bars[1].address));
    command(a, Quiesce);
    command(a, Reset);
    if (!(regs[0] & 1) || !(regs[2] & 1))
    {
        free_frames(base, Pages);
        return -ENODEV;
    }
    regs[0]      = 1;
    regs[2]      = 1;
    uint32_t low = command(a, 0xf00d0003), high = command(a, 0xf00d0004);
    memcpy(a->mac, &low, 4);
    memcpy(a->mac + 4, &high, 2);
    if (!ethernet::valid_mac(a->mac))
    {
        free_frames(base, Pages);
        return -EIO;
    }
    regs[0x28 / 4] = low;
    regs[0x30 / 4] = high;
    configure(a);
    notify(a, 0, 1);
    regs[0x10 / 4] = uint32_t(base);
    regs[0x18 / 4] = uint32_t(base >> 32);
    uint32_t error = command(a, Activate);
    if (!error)
    {
        notify(a, RxDoorbell, a->rxPost[0].slot);
        notify(a, BodyDoorbell, a->rxPost[1].slot);
        if (ethernet::publish(pci, a, a->mac, send, receive)) return 0;
    }
    else
        printk("vmxnet3: activate failed 0x%x\n", error);
    command(a, Quiesce);
    command(a, Reset);
    regs[0x10 / 4] = regs[0x18 / 4] = 0;
    free_frames(base, Pages);
    return error ? -EIO : -ENOSPC;
}
} // namespace

extern "C" __attribute__((used, visibility("default"))) int dlmain()
{
    return ethernet::probe("vmxnet3", 0x15ad, 0x07b0, attach);
}
