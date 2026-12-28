// SPDX-License-Identifier: Apache-2.0
#pragma once

extern "C" {
#include <net/netdev_state.h>
#include <pci/pci.h>
#include <proto.hpp>
}
#include <errno.h>

namespace ethernet {
inline bool valid_mac(const uint8_t *mac)
{
    return !(mac[0] & 1) && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
}

// Only enable the requested BAR space. Never echo PCI status (write-one-to-clear).
inline void enable(pci_device_t *pci, uint16_t space)
{
    auto    *op      = pci->op;
    uint32_t command = op->read(pci->bus, pci->slot, pci->func, pci->segment, PCI_CONF_COMMAND) & 0xffff;
    op->write(pci->bus, pci->slot, pci->func, pci->segment, PCI_CONF_COMMAND,
              command | space | PCI_COMMAND_MASTER | PCI_RCMD_DISABLE_INTR);
}

inline int probe(const char *driver, uint16_t vendor, uint16_t device, int (*start)(pci_device_t *))
{
    pci_device_t *devices[PCI_DEVICE_MAX];
    uint32_t      count = 0;
    pci_find_class_n(devices, &count, 0x020000);
    int result = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        auto *pci = devices[i];
        if (pci->vendor_id != vendor || pci->device_id != device) continue;
        int status = start(pci);
        printk("%s: PCI %04x:%02x:%02x.%u %04x:%04x init=%d\n", driver, pci->segment, pci->bus, pci->slot, pci->func,
               vendor, device, status);
        if (status) result = status;
    }
    return result;
}

inline bool publish(pci_device_t *pci, void *device, const uint8_t *mac, netdev_send_t send, netdev_recv_t receive,
                    const NetdevRxIrqOps *irq = nullptr)
{
    NetdevRegistration registration = {sizeof(NetdevRegistration),
                                       1,
                                       NetdevKind::Ethernet,
                                       true,
                                       device,
                                       mac,
                                       1500,
                                       send,
                                       receive,
                                       pci,
                                       irq,
                                       nullptr,
                                       nullptr};
    return netdev_register(&registration) != nullptr;
}
} // namespace ethernet
