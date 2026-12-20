#include <acpi/pci_irq.h>
#include <apic/irq.h>
#include <cpu/lock.h>
#include <dlinker.h>
#include <net/netdev_state.h>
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
    bool ready;
    bool link_up;
    uint32_t link_generation;
    NetdevKind kind;
    char name[16];
};

static RegisteredNetdev g_devices[MAX_NETDEV_NUM];
static unsigned g_device_count;
static netdev_t *g_default_netdev;
static spin_t g_netdev_lock = SPIN_INIT;

static LevelIrqResult netdev_rx_interrupt(void *context);

static RegisteredNetdev *registered_device(netdev_t *device)
{
    if (device == nullptr) return nullptr;
    for (auto &entry : g_devices)
        if (device == &entry.device && __atomic_load_n(&entry.ready, __ATOMIC_ACQUIRE)) return &entry;
    return nullptr;
}

netdev_t *netdev_register(const NetdevRegistration *registration)
{
    if (!registration || registration->size != sizeof(*registration) || registration->version != 1) return nullptr;
    const auto &r = *registration;
    if (!r.desc || !r.mac || !r.send || !r.recv || !r.mtu) return nullptr;
    if (r.kind != NetdevKind::Ethernet && r.kind != NetdevKind::Wifi) return nullptr;
    if (r.rx_ops && (!r.pci || !r.rx_ops->acknowledge || !r.rx_ops->arm)) return nullptr;
    if (r.setup_irq && (!r.rx_ops || !r.start)) return nullptr;

    RegisteredNetdev *registered = nullptr;
    spin_lock(&g_netdev_lock);
    // Re-registering a device must not create duplicate interrupt consumers.
    for (unsigned i = 0; i < g_device_count; ++i)
        if (g_devices[i].device.desc == r.desc)
        {
            spin_unlock(&g_netdev_lock);
            return nullptr;
        }
    if (g_device_count < MAX_NETDEV_NUM)
    {
        unsigned kind_index = 0;
        for (unsigned i = 0; i < g_device_count; ++i)
            if (g_devices[i].kind == r.kind) ++kind_index;
        auto &entry = g_devices[g_device_count++];
        entry.device.desc = r.desc;
        entry.device.mtu = r.mtu;
        memcpy(entry.device.mac, r.mac, sizeof(entry.device.mac));
        entry.device.send = r.send;
        entry.device.recv = r.recv;
        entry.pci = r.pci;
        entry.ops = r.rx_ops;
        entry.irq = -1;
        entry.link_up = r.link_up;
        entry.kind = r.kind;
        entry.name[0] = r.kind == NetdevKind::Wifi ? 'w' : 'e';
        entry.name[1] = '0' + kind_index;
        registered = &entry;
    }
    spin_unlock(&g_netdev_lock);
    if (!registered) return nullptr;

    if (r.setup_irq != nullptr)
    {
        uint32_t address;
        uint16_t data;
        int irq = apic_reserve_message_irq(netdev_rx_interrupt, registered, &address, &data);
        if (irq >= 0)
        {
            if (r.setup_irq(r.desc, r.pci, address, data))
            {
                registered->irq = irq;
                printk("netdev: RX interrupt routed to MSI-X vector %u\n", (unsigned)(data & 0xff));
            }
            else
                apic_release_unused_message_irq(irq);
        }
    }

    // Select the interrupt mode before the driver enables the queues and
    // publish only a device whose transport has completed initialization.
    if (r.start != nullptr) r.start(r.desc);
    __atomic_store_n(&registered->ready, true, __ATOMIC_RELEASE);
    netdev_t *expected = nullptr;
    __atomic_compare_exchange_n(&g_default_netdev, &expected, &registered->device, false,
                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    return &registered->device;
}
EXPORT_SYMBOL(netdev_register);

void regist_netdev_with_message_irq(void *desc, uint8_t *mac, uint32_t mtu, netdev_send_t send, netdev_recv_t recv,
                                   pci_device_t *pci, const NetdevRxIrqOps *ops, NetdevSetupMessageIrq setup,
                                   NetdevStart start)
{
    NetdevRegistration registration = {sizeof(NetdevRegistration), 1, NetdevKind::Ethernet, true,
                                      desc, mac, mtu, send, recv, pci, ops, setup, start};
    netdev_register(&registration);
}
EXPORT_SYMBOL(regist_netdev_with_message_irq);

netdev_t *netdev_find(uint32_t id)
{
    if (id == 0 || id > MAX_NETDEV_NUM) return nullptr;
    auto &entry = g_devices[id - 1];
    return __atomic_load_n(&entry.ready, __ATOMIC_ACQUIRE) ? &entry.device : nullptr;
}
EXPORT_SYMBOL(netdev_find);

const pci_device_t *netdev_controller(netdev_t *device)
{
    auto *entry = registered_device(device);
    return entry ? entry->pci : nullptr;
}

int netdev_get_info(netdev_t *device, NetdevInfo *info)
{
    if (!info) return -EINVAL;
    auto *entry = registered_device(device);
    if (!entry) return -ENODEV;
    *info = {};
    info->id = static_cast<uint32_t>(entry - g_devices) + 1;
    info->kind = entry->kind;
    memcpy(info->name, entry->name, sizeof(info->name));
    info->link_up = __atomic_load_n(&entry->link_up, __ATOMIC_ACQUIRE);
    info->link_generation = __atomic_load_n(&entry->link_generation, __ATOMIC_ACQUIRE);
    return 0;
}
EXPORT_SYMBOL(netdev_get_info);

int netdev_select(netdev_t *device)
{
    auto *entry = registered_device(device);
    if (!entry) return -ENODEV;
    netdev_t *previous = __atomic_exchange_n(&g_default_netdev, device, __ATOMIC_ACQ_REL);
    if (previous != device)
    {
        netdev_notify_rx(previous);
        netdev_notify_rx(device);
    }
    return 0;
}
EXPORT_SYMBOL(netdev_select);

bool netdev_link_up(netdev_t *device)
{
    auto *entry = registered_device(device);
    return entry && __atomic_load_n(&entry->link_up, __ATOMIC_ACQUIRE);
}
EXPORT_SYMBOL(netdev_link_up);

int netdev_set_link(netdev_t *device, bool up)
{
    auto *entry = registered_device(device);
    if (!entry) return -ENODEV;
    if (__atomic_exchange_n(&entry->link_up, up, __ATOMIC_ACQ_REL) != up)
    {
        __atomic_add_fetch(&entry->link_generation, 1U, __ATOMIC_RELEASE);
        netdev_notify_rx(device);
    }
    return 0;
}
EXPORT_SYMBOL(netdev_set_link);

void netdev_notify_rx(netdev_t *device)
{
    auto *entry = registered_device(device);
    if (entry) futex_notify_kernel_reschedule(&entry->rx_generation);
}
EXPORT_SYMBOL(netdev_notify_rx);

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
    auto *registered = registered_device(device);
    if (!registered || !registered->ops) return -ENODEV;
    RegisteredNetdev &entry = *registered;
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
    auto *registered = registered_device(device);
    if (!registered || !apic_device_irq_active(registered->irq))
    {
        scheduler_sleep_ns(POLL_NS);
        return;
    }
    RegisteredNetdev &entry = *registered;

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
