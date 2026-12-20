// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <net/netdev_rx.h>

enum class NetdevKind : uint32_t
{
    Ethernet = 1,
    Wifi = 2,
};

struct NetdevRegistration
{
    uint32_t size;
    uint32_t version;
    NetdevKind kind;
    bool link_up;
    void *desc;
    const uint8_t *mac;
    uint32_t mtu;
    netdev_send_t send;
    netdev_recv_t recv;
    pci_device_t *pci;
    const NetdevRxIrqOps *rx_ops;
    NetdevSetupMessageIrq setup_irq;
    NetdevStart start;
};

struct NetdevInfo
{
    uint32_t id;
    NetdevKind kind;
    uint32_t link_generation;
    char name[16];
    bool link_up;
};

// Registrations and callback storage live until shutdown. The existing netdev_t
// layout remains unchanged for modules using the original Ethernet ABI.
netdev_t *netdev_register(const NetdevRegistration *registration);
netdev_t *netdev_find(uint32_t id);
const pci_device_t *netdev_controller(netdev_t *device);
int netdev_get_info(netdev_t *device, NetdevInfo *info);
int netdev_select(netdev_t *device);
bool netdev_link_up(netdev_t *device);
// Wi-Fi publishes link-up only after the controlled port is authorized.
int netdev_set_link(netdev_t *device, bool up);
// Notify after publishing RX data or link state, outside device spin locks.
void netdev_notify_rx(netdev_t *device);
