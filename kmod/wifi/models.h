// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

namespace wifi
{
enum class DeviceFamily : uint32_t
{
    Intel8000,
    Intel22000,
    IntelAx210,
};

struct Model
{
    const char *name;
    DeviceFamily family;
    const char *firmware;
    const char *pnvm;
    uint32_t firmware_api;
    uint32_t tx_queues;
    bool separate_init_image;
    bool bisr_workaround;
};

const Model *find_model(uint16_t vendor, uint16_t device, uint16_t subsystem_device = 0xffff);
}
