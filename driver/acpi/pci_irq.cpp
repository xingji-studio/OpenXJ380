#include "platform.h"

#include <acpi/pci_irq.h>
#include <errno.h>
#include <uacpi/resources.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

namespace {
struct LinkIrq
{
    uint32_t index;
    PciIntxRoute *route;
    bool found;
};

static uacpi_iteration_decision read_link_irq(void *context, uacpi_resource *resource)
{
    auto &link = *static_cast<LinkIrq *>(context);
    if (link.index != 0)
    {
        --link.index;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    auto read_irq = [&](const auto &irq)
    {
        if (irq.num_irqs == 1 && irq.triggering == UACPI_TRIGGERING_LEVEL &&
            irq.polarity <= UACPI_POLARITY_ACTIVE_LOW)
        {
            *link.route = {irq.irqs[0], irq.polarity == UACPI_POLARITY_ACTIVE_LOW};
            link.found = true;
        }
    };
    if (resource->type == UACPI_RESOURCE_TYPE_IRQ)
        read_irq(resource->irq);
    else if (resource->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ)
        read_irq(resource->extended_irq);
    return UACPI_ITERATION_DECISION_BREAK;
}

struct RootIntxRequest
{
    pci_device_t *device;
    uint8_t pin;
    PciIntxRoute *route;
    bool found;
};

static bool root_id(uacpi_namespace_node *node, const char *method, uint64_t expected)
{
    uint64_t id = 0;
    uacpi_status status = uacpi_eval_simple_integer(node, method, &id);
    return (status == UACPI_STATUS_OK && id == expected) || (status == UACPI_STATUS_NOT_FOUND && expected == 0);
}

static uacpi_iteration_decision read_root_intx(void *context, uacpi_namespace_node *node, uacpi_u32)
{
    auto &request = *static_cast<RootIntxRequest *>(context);
    const pci_device_t &device = *request.device;
    if (!root_id(node, "_SEG", device.segment) || !root_id(node, "_BBN", device.bus))
        return UACPI_ITERATION_DECISION_CONTINUE;

    uacpi_pci_routing_table *table = nullptr;
    if (uacpi_get_pci_routing_table(node, &table) != UACPI_STATUS_OK) return UACPI_ITERATION_DECISION_CONTINUE;
    const uacpi_pci_routing_table_entry *entry = nullptr;
    for (size_t i = 0; i < table->num_entries; ++i)
    {
        const auto &candidate = table->entries[i];
        if (candidate.pin != request.pin || (candidate.address >> 16) != device.slot) continue;
        uint16_t function = (uint16_t)candidate.address;
        if (function == 0xffff) entry = &candidate;
        if (function == device.func)
        {
            entry = &candidate;
            break;
        }
    }
    if (entry && entry->source)
    {
        LinkIrq link = {entry->index, request.route, false};
        uacpi_status status = uacpi_for_each_device_resource(entry->source, "_CRS", read_link_irq, &link);
        request.found = status == UACPI_STATUS_OK && link.found;
    }
    else if (entry)
    {
        *request.route = {entry->index, true};
        request.found = true;
    }
    uacpi_free_pci_routing_table(table);
    return request.found ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}
} // namespace

int acpi_pci_intx_route(pci_device_t *device, PciIntxRoute *route)
{
    int status = acpi_runtime_pci_irq_status();
    if (status < 0) return status;

    // The PCI line byte is a firmware PIC assignment. Match the pin via _PRT.
    uint8_t pin = (uint8_t)(pci_read_command(device, 0x3c) >> 8);
    if (pin < 1 || pin > 4) return -ENODEV;
    RootIntxRequest request = {device, (uint8_t)(pin - 1), route, false};
    static const char *const root_ids[] = {"PNP0A03", "PNP0A08", nullptr};
    if (uacpi_find_devices_at(uacpi_namespace_root(), root_ids, read_root_intx, &request) != UACPI_STATUS_OK)
        return -ENODEV;
    return request.found ? 0 : -ENODEV;
}
