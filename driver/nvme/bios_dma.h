#pragma once
// SPDX-License-Identifier: Apache-2.0

// A BIOS that boots a CD or USB device may assign NVMe BARs while
// leaving bus mastering off. Call only after CC.EN and CSTS.RDY have
// cleared and the driver has supplied its own admin queue addresses.
static bool bios_nvme_enable_dma(uint64_t bar, uint64_t size)
{
    pci_device_t *device = nullptr;
    for (uint32_t i = 0; i < get_pci_num() && i < PCI_DEVICE_MAX; ++i)
    {
        auto *candidate = pci_devices[i];
        if (!candidate || candidate->bars[0].address != bar) continue;
        if (device || candidate->bars[0].size != size || (candidate->class_code >> 8) != 0x0108) return false;
        device = candidate;
    }
    if (!device || !device->op || !device->op->read) return false;
    auto command = [device]() {
        return device->op->read(device->bus, device->slot, device->func, device->segment, PCI_CONF_COMMAND);
    };
    uint32_t before = command();
    if (before == 0xffffffffU || !(before & PCI_COMMAND_MEMORY)) return false;
    if (before & PCI_COMMAND_MASTER) return true;
    if (!device->op->write) return false;
    // The high word contains write-one-to-clear PCI status bits.
    device->op->write(device->bus, device->slot, device->func, device->segment, PCI_CONF_COMMAND,
                      (before & 0xffffU) | PCI_COMMAND_MASTER);
    uint32_t after = command();
    return after != 0xffffffffU && (after & 0xffffU) == ((before & 0xffffU) | PCI_COMMAND_MASTER);
}
