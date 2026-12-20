// SPDX-License-Identifier: Apache-2.0
#include <cpu/lock.h>
#include <device_inventory.h>
#include <dlinker.h>
#include <net/netdev_state.h>
#include <syscall/xapi_user.h>

static_assert(sizeof(XapiPciDevice) == 80 && sizeof(XapiDeviceInfo) == 96);

namespace {
// PCI discovery finishes before userspace starts. Keep the read-only identity
// list independent of the endpoint table used by drivers (bridges also count).
XapiPciDevice *pci;
size_t         pciCount, pciCapacity;
bool           pciIncomplete;

// Hotplug readers never follow a driver-owned pointer. The key is used only
// for removal and never crosses the syscall boundary.
struct Entry
{
    const void    *key;
    XapiDeviceInfo info;
    Entry         *next;
};
Entry *first;
size_t count;
spin_t inventoryLock = SPIN_INIT;
} // namespace

void inventory_add_pci(const XapiPciDevice &info)
{
    if (pciCount == pciCapacity)
    {
        size_t capacity = pciCapacity ? pciCapacity * 2 : 32;
        auto  *next     = static_cast<XapiPciDevice *>(malloc(capacity * sizeof(*pci)));
        if (!next)
        {
            pciIncomplete = true;
            return;
        }
        if (pci)
        {
            memcpy(next, pci, pciCount * sizeof(*pci));
            free(pci);
        }
        pci         = next;
        pciCapacity = capacity;
    }
    pci[pciCount++] = info;
}

uint64_t do_xapi_ListPCI(uint64_t output, uint64_t capacity)
{
    if (pciIncomplete) return -ENOMEM;
    if (!capacity) return pciCount;
    if (!output) return -EINVAL;
    size_t copied = capacity < pciCount ? capacity : pciCount;
    if (!copied) return 0;
    if (!copy_to_user_pagedir(xapi_current_pagedir(), (void *)output, pci, copied * sizeof(*pci))) return -EFAULT;
    return copied;
}

void inventory_publish(const void *key, const XapiDeviceInfo *info)
{
    auto *entry = static_cast<Entry *>(malloc(sizeof(Entry)));
    if (!entry)
    {
        printk("device inventory: allocation failed\n");
        return;
    }
    entry->key  = key;
    entry->info = *info;
    spin_lock(&inventoryLock);
    entry->next = first;
    first       = entry;
    ++count;
    spin_unlock(&inventoryLock);
}
EXPORT_SYMBOL(inventory_publish);

void inventory_remove(const void *key)
{
    spin_lock(&inventoryLock);
    Entry **link = &first;
    while (*link && (*link)->key != key)
        link = &(*link)->next;
    Entry *found = *link;
    if (found)
    {
        *link = found->next;
        --count;
    }
    spin_unlock(&inventoryLock);
    if (found) free(found);
}
EXPORT_SYMBOL(inventory_remove);

uint64_t do_xapi_ListDevices(uint64_t output, uint64_t capacity)
{
    spin_lock(&inventoryLock);
    size_t available = count;
    spin_unlock(&inventoryLock);
    // Network registrations are pinned until shutdown, including interfaces
    // other than the current default. Do not assume IDs are contiguous.
    netdev_t *interfaces[MAX_NETDEV_NUM];
    size_t    registered = 0;
    for (unsigned id = 1; id <= MAX_NETDEV_NUM; ++id)
        if (auto *dev = netdev_find(id)) interfaces[registered++] = dev;
    available += registered;
    if (!capacity) return available;
    if (!output) return -EINVAL;
    size_t limit = capacity < available ? capacity : available;
    if (!limit) return 0;
    auto *snapshot = static_cast<XapiDeviceInfo *>(malloc(limit * sizeof(XapiDeviceInfo)));
    if (!snapshot) return -ENOMEM;

    size_t copied = 0;
    spin_lock(&inventoryLock);
    for (Entry *p = first; p && copied < limit; p = p->next)
        snapshot[copied++] = p->info;
    spin_unlock(&inventoryLock);

    for (unsigned i = 0; i < registered && copied < limit; ++i)
    {
        NetdevInfo port = {};
        if (netdev_get_info(interfaces[i], &port)) continue;
        auto &info = snapshot[copied++];
        info       = {};
        info.id    = port.id;
        info.kind  = XDEVICE_NETWORK;
        memcpy(info.name, port.name, sizeof(port.name));
        if (const auto *controller = netdev_controller(interfaces[i]))
        {
            info.segment    = controller->segment;
            info.bus        = controller->bus;
            info.slot       = controller->slot;
            info.function   = controller->func;
            info.vendor_id  = controller->vendor_id;
            info.product_id = controller->device_id;
        }
    }

    bool ok = copy_to_user_pagedir(xapi_current_pagedir(), (void *)output, snapshot, copied * sizeof(*snapshot));
    free(snapshot);
    return ok ? copied : uint64_t(-EFAULT);
}
