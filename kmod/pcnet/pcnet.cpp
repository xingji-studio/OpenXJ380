// SPDX-License-Identifier: Apache-2.0
// AMD PCnet-PCI II (Am79C970A), software style 2, 32-bit DMA and word I/O.
#include "../pci_ethernet.h"

namespace {
constexpr unsigned RingLog = 5, Count = 1U << RingLog, Buffer = 2048;
constexpr uint32_t Own = 1U << 31, Error = 1U << 30, WholeFrame = 3U << 24;
constexpr uint16_t Stop = 4, Start = 2, Init = 1, InitDone = 0x100, DemandTx = 8;

struct Descriptor
{
    uint32_t address, control, message, reserved;
};

struct InitBlock
{
    uint16_t mode;
    uint8_t  rxLength, txLength;
    uint8_t  mac[6];
    uint16_t reserved;
    uint32_t multicast[2];
    uint32_t rxBase, txBase;
};
static_assert(sizeof(InitBlock) == 28 && sizeof(Descriptor) == 16);

struct Adapter
{
    InitBlock init;
    alignas(16) Descriptor rx[Count], tx[Count];
    uint8_t  rxData[Count][Buffer], txData[Count][Buffer];
    uint16_t port;
    unsigned nextRx, nextTx;
};
constexpr unsigned Pages = (sizeof(Adapter) + PAGE_SIZE - 1) / PAGE_SIZE;

uint16_t read16(uint16_t port)
{
    uint16_t value;
    asm volatile("inw %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

void write16(uint16_t port, uint16_t value)
{
    asm volatile("outw %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

void csr(Adapter *a, unsigned index, uint16_t value)
{
    write16(a->port + 0x12, index);
    write16(a->port + 0x10, value);
}

uint32_t physical(void *p)
{
    return (uintptr_t)virt_to_phys((uintptr_t)p);
}

int send(void *opaque, void *frame, uint32_t length)
{
    auto *a = static_cast<Adapter *>(opaque);
    if (length < 14 || length > 1518) return -EMSGSIZE;
    auto &d = a->tx[a->nextTx];
    if (__atomic_load_n(&d.control, __ATOMIC_ACQUIRE) & Own) return -ENOBUFS;
    auto *data = a->txData[a->nextTx];
    memcpy(data, frame, length);
    unsigned bytes = length < 60 ? 60 : length;
    if (bytes > length) memset(data + length, 0, bytes - length);
    d.message = 0;
    __atomic_store_n(&d.control, Own | WholeFrame | uint16_t(-bytes), __ATOMIC_RELEASE);
    a->nextTx = (a->nextTx + 1) % Count;
    csr(a, 0, DemandTx | 0x0200); // Acknowledge any previous TX completion.
    return length;
}

int receive(void *opaque, void *frame, uint32_t capacity)
{
    auto *a = static_cast<Adapter *>(opaque);
    for (unsigned n = 0; n < Count; ++n)
    {
        auto    &d      = a->rx[a->nextRx];
        uint32_t status = __atomic_load_n(&d.control, __ATOMIC_ACQUIRE);
        if (status & Own) break;
        // MCNT includes the four-byte frame check sequence, unlike lwIP.
        unsigned bytes = d.message & 0xfff;
        bool     ok =
            (status & (Error | WholeFrame)) == WholeFrame && bytes >= 18 && bytes <= Buffer && bytes - 4 <= capacity;
        if (ok) memcpy(frame, a->rxData[a->nextRx], bytes - 4);
        d.message = 0;
        __atomic_store_n(&d.control, Own | uint16_t(-Buffer), __ATOMIC_RELEASE);
        a->nextRx = (a->nextRx + 1) % Count;
        if (ok) return bytes - 4;
    }
    return 0;
}

int attach(pci_device_t *pci)
{
    auto bar = pci->bars[0];
    if (bar.mmio || !bar.address || bar.address > 0xffe0) return -ENODEV;
    uint64_t base = alloc_frames_dma32(Pages);
    if (!base) return -ENOMEM;
    auto *a = static_cast<Adapter *>(phys_to_virt(base));
    memset(a, 0, sizeof(*a));
    a->port = bar.address;
    ethernet::enable(pci, PCI_COMMAND_IO);
    // Firmware may have selected DWORD I/O. Reset both access modes before WIO.
    uint32_t ignored;
    asm volatile("inl %1, %0" : "=a"(ignored) : "Nd"(uint16_t(a->port + 0x18)) : "memory");
    (void)read16(a->port + 0x14);
    csr(a, 0, Stop);
    write16(a->port + 0x12, 20);
    write16(a->port + 0x16, 2); // BCR20 selects the 32-bit descriptor format.
    for (unsigned i = 0; i < 6; i += 2)
    {
        uint16_t word      = read16(a->port + i);
        a->init.mac[i]     = word;
        a->init.mac[i + 1] = word >> 8;
    }
    a->init.rxLength = a->init.txLength = RingLog << 4;
    a->init.multicast[0] = a->init.multicast[1] = 0xffffffff; // Include IPv6 neighbor discovery.
    a->init.rxBase                              = physical(a->rx);
    a->init.txBase                              = physical(a->tx);
    for (unsigned i = 0; i < Count; ++i)
    {
        a->rx[i].address = physical(a->rxData[i]);
        a->rx[i].control = Own | uint16_t(-Buffer);
        a->tx[i].address = physical(a->txData[i]);
    }
    csr(a, 1, base);
    csr(a, 2, base >> 16);
    csr(a, 0, Init);
    int      result = -ETIMEDOUT;
    uint64_t start  = nanoTime();
    do
    {
        uint16_t status = read16(a->port + 0x10);
        if (status & 0x0800)
        {
            result = -EIO;
            break;
        }
        if (!(status & InitDone)) continue;
        csr(a, 0, InitDone | Start);
        if (!ethernet::valid_mac(a->init.mac) || (read16(a->port + 0x10) & 0x30) != 0x30)
            result = -EIO;
        else if (!ethernet::publish(pci, a, a->init.mac, send, receive))
            result = -ENOSPC;
        else
            return 0;
        break;
    } while (nanoTime() - start < 100000000ULL);
    csr(a, 0, Stop);
    free_frames(base, Pages);
    return result;
}
} // namespace

extern "C" __attribute__((used, visibility("default"))) int dlmain()
{
    return ethernet::probe("pcnet", 0x1022, 0x2000, attach);
}
