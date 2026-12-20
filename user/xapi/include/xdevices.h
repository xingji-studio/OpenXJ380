// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "stdint.h"

#define XAPI_LIST_PCI     7524
#define XAPI_LIST_DEVICES 7525

// Identity only. No kernel pointers, BAR mappings, or writable PCI configuration.
typedef struct
{
    uint32_t class_code; // base class << 16 | subclass << 8 | programming interface
    uint16_t vendor_id, device_id, segment;
    uint8_t  bus, slot, function, revision_id, header_type, reserved;
    char     name[64]; // PCI class description, not a driver binding
} XapiPciDevice;

#define XDEVICE_DISK        1
#define XDEVICE_PARTITION   2
#define XDEVICE_STREAM      3
#define XDEVICE_FRAMEBUFFER 4
#define XDEVICE_USB         5
#define XDEVICE_NETWORK     6
#define XDEVICE_OPTICAL     7

typedef struct
{
    uint64_t size_bytes;
    uint32_t kind, id, sector_size;
    // USB VID/PID or network controller PCI IDs (zero if unavailable).
    // The PCI address belongs to the USB host controller or network adapter.
    uint16_t vendor_id, product_id, segment;
    uint8_t  bus, slot, function, device_class, subclass, protocol;
    char     name[64]; // Device name, USB port path or network interface
} XapiDeviceInfo;

#ifdef __cplusplus
extern "C" {
#endif
// Pass (NULL, 0) for the count. Otherwise returns the number of records
// copied (at most capacity), or a negative errno. No ownership transfer.
int64_t xapi_ListPCI(XapiPciDevice *devices, uint64_t capacity);
int64_t xapi_ListDevices(XapiDeviceInfo *devices, uint64_t capacity);
#ifdef __cplusplus
}
#endif
