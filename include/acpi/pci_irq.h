#pragma once

#include <pci/pci.h>

struct PciIntxRoute
{
    uint32_t gsi;
    bool active_low;
};

// Resolve an already configured root-bus route in task context. -EAGAIN means
// that the ACPI worker is still initializing the firmware namespace.
int acpi_pci_intx_route(pci_device_t *device, PciIntxRoute *route);
