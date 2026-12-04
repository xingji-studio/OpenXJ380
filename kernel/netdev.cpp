#include <acpi/pci_irq.h>
#include <apic/irq.h>
#include <cpu/lock.h>
#include <dlinker.h>
#include <net/netdev_rx.h>
#include <proto.hpp>
#include <task/futex.h>

struct RegisteredNetdev
{
    netdev_t device;
    pci_device_t *pci;
    const NetdevRxIrqOps *ops;
    uint32_t rx_generation;
    int irq;
    bool waiting;
};

static RegisteredNetdev g_devices[MAX_NETDEV_NUM];
static unsigned g_device_count;
static netdev_t *g_default_netdev;
static spin_t g_netdev_lock = SPIN_INIT;

static LevelIrqResult netdev_rx_interrupt(void *context);

void regist_netdev_with_message_irq(void *desc, uint8_t *mac, uint32_t mtu, netdev_send_t send, netdev_recv_t recv,
                                   pci_device_t *pci, const NetdevRxIrqOps *ops, NetdevSetupMessageIrq setup,
                                   NetdevStart start)
{
    if (desc == NULL || mac == NULL || send == NULL || recv == NULL || mtu == 0)
        return;
    if (ops && (!pci || !ops->acknowledge || !ops->arm)) return;
    if (setup && (!ops || !start)) return;

    RegisteredNetdev *primary = nullptr;
    spin_lock(&g_netdev_lock);
    if (g_device_count < MAX_NETDEV_NUM)
    {
        auto &entry = g_devices[g_device_count++];
        entry.device.desc = desc;
        entry.device.mtu = mtu;
        memcpy(entry.device.mac, mac, sizeof(entry.device.mac));
        entry.device.send = send;
        entry.device.recv = recv;
        entry.pci = pci;
        entry.ops = ops;
        entry.irq = -1;
        if (g_device_count == 1) primary = &entry;
    }
    spin_unlock(&g_netdev_lock);

    if (primary != nullptr && setup != nullptr)
    {
        uint32_t address;
        uint16_t data;
        int irq = apic_reserve_message_irq(netdev_rx_interrupt, primary, &address, &data);
        if (irq >= 0)
        {
            if (setup(desc, pci, address, data))
            {
                primary->irq = irq;
                printk("netdev: RX interrupt routed to MSI-X vector %u\n", (unsigned)(data & 0xff));
            }
            else
                apic_release_unused_message_irq(irq);
        }
    }

    // Select the interrupt mode before the driver enables the queues and
    // publish only a device whose transport has completed initialization.
    if (start != nullptr) start(desc);
    if (primary != nullptr)
        __atomic_store_n(&g_default_netdev, &primary->device, __ATOMIC_RELEASE);
}
EXPORT_SYMBOL(regist_netdev_with_message_irq);

void regist_netdev_with_rx_irq(void *desc, uint8_t *mac, uint32_t mtu, netdev_send_t send, netdev_recv_t recv,
                              pci_device_t *pci, const NetdevRxIrqOps *ops)
{
    regist_netdev_with_message_irq(desc, mac, mtu, send, recv, pci, ops, nullptr, nullptr);
}
EXPORT_SYMBOL(regist_netdev_with_rx_irq);

void regist_netdev(void *desc, uint8_t *mac, uint32_t mtu, netdev_send_t send, netdev_recv_t recv)
{
    regist_netdev_with_rx_irq(desc, mac, mtu, send, recv, nullptr, nullptr);
}
EXPORT_SYMBOL(regist_netdev);

netdev_t *get_default_netdev()
{
    return __atomic_load_n(&g_default_netdev, __ATOMIC_ACQUIRE);
}
EXPORT_SYMBOL(get_default_netdev);

static LevelIrqResult netdev_rx_interrupt(void *context)
{
    auto &entry = *static_cast<RegisteredNetdev *>(context);
    if (!entry.ops->acknowledge(entry.device.desc)) return LevelIrqResult::Unclaimed;
    bool waiting = __atomic_load_n(&entry.waiting, __ATOMIC_ACQUIRE);
    futex_notify_kernel_reschedule(&entry.rx_generation);
    return waiting ? LevelIrqResult::Reschedule : LevelIrqResult::Handled;
}

int netdev_start_rx_irq(netdev_t *device)
{
    RegisteredNetdev &entry = g_devices[0];
    if (device != &entry.device || !entry.ops) return -ENODEV;
    if (entry.irq >= 0) return 0;

    PciIntxRoute route = {};
    int status = acpi_pci_intx_route(entry.pci, &route);
    if (status < 0) return status;
    entry.irq = ioapic_register_level_irq(route.gsi, route.active_low, netdev_rx_interrupt, &entry);
    if (entry.irq < 0) return entry.irq;

    uint32_t command = pci_read_command(entry.pci, PCI_CONF_COMMAND) & 0xffffU;
    pci_write_command(entry.pci, PCI_CONF_COMMAND, command & ~PCI_RCMD_DISABLE_INTR);
    printk("netdev: RX interrupt routed to GSI %u\n", (unsigned)route.gsi);
    return 0;
}
EXPORT_SYMBOL(netdev_start_rx_irq);

void netdev_wait_rx(netdev_t *device, bool received)
{
    static constexpr uint64_t POLL_NS = 1000000ULL;
    static constexpr uint64_t IDLE_WATCHDOG_NS = 20000000ULL;
    RegisteredNetdev &entry = g_devices[0];
    if (device != &entry.device || !apic_device_irq_active(entry.irq))
    {
        scheduler_sleep_ns(POLL_NS);
        return;
    }

    // A packet may arrive after the drain, while arming, or before WAIT is
    // published. The ring recheck and generation comparison cover those gaps.
    uint32_t observed = __atomic_load_n(&entry.rx_generation, __ATOMIC_ACQUIRE);
    if (!entry.ops->arm(device->desc)) return;
    __atomic_store_n(&entry.waiting, true, __ATOMIC_RELEASE);
    // Poll sooner during a transfer if the device misses a notification.
    uint64_t deadline = bootNanoTime() + (received ? POLL_NS : IDLE_WATCHDOG_NS);
    int result = futex_wait_kernel(&entry.rx_generation, observed, deadline);
    __atomic_store_n(&entry.waiting, false, __ATOMIC_RELEASE);
    if (result != 0 && result != -EAGAIN && result != -ETIMEDOUT) scheduler_sleep_ns(POLL_NS);
}
EXPORT_SYMBOL(netdev_wait_rx);

int netdev_send(netdev_t *dev, void *data, uint32_t len) {
    if (dev == NULL || data == NULL || dev->send == NULL) {
        return -EINVAL;
    }

    if (len == 0) {
        return 0;
    }
    if (len > dev->mtu) {
        return -EMSGSIZE;
    }

    return dev->send(dev->desc, data, len);
}
EXPORT_SYMBOL(netdev_send);

int netdev_recv(netdev_t *dev, void *data, uint32_t len) {
    if (dev == NULL || data == NULL || dev->recv == NULL) {
        return -EINVAL;
    }

    if (len == 0) {
        return 0;
    }

    int ret = dev->recv(dev->desc, data, len);

    return ret;
}
EXPORT_SYMBOL(netdev_recv);
