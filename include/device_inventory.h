// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <xdevices.h>

void     inventory_add_pci(const XapiPciDevice &info);
void     inventory_publish(const void *key, const XapiDeviceInfo *info);
void     inventory_remove(const void *key);
uint64_t do_xapi_ListPCI(uint64_t output, uint64_t capacity);
uint64_t do_xapi_ListDevices(uint64_t output, uint64_t capacity);
