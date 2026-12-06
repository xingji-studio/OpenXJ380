#pragma once

#include <netdev.h>
#include <pci/pci.h>

struct NetdevRxIrqOps
{
    // Acknowledge and suppress further RX notifications in hard IRQ context.
    bool (*acknowledge)(void *device);
    // Rearm and check the RX ring. Return false with RX masked if work is ready.
    bool (*arm)(void *device);
};

void regist_netdev_with_rx_irq(void *desc, uint8_t *mac, uint32_t mtu, netdev_send_t send, netdev_recv_t recv,
                              pci_device_t *pci, const NetdevRxIrqOps *ops);

using NetdevStart = void (*)(void *device);
// A failed setup leaves message interrupts masked so the kernel can use INTx.
using NetdevSetupMessageIrq = bool (*)(void *device, pci_device_t *pci, uint32_t address, uint16_t data);
// Configure the receive interrupt before the transport starts accepting packets.
void regist_netdev_with_message_irq(void *desc, uint8_t *mac, uint32_t mtu, netdev_send_t send, netdev_recv_t recv,
                                   pci_device_t *pci, const NetdevRxIrqOps *ops, NetdevSetupMessageIrq setup,
                                   NetdevStart start);

// One network worker is the sole consumer of each registered device's RX ring.
int netdev_start_rx_irq(netdev_t *device);
void netdev_wait_rx(netdev_t *device, bool received);
