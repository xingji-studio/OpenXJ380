// SPDX-License-Identifier: Apache-2.0
#include "models.h"

namespace wifi
{
// Device IDs and firmware API limits follow the fixed upstream v6.6 PCI and
// cfg/8000.c, cfg/22000.c, cfg/ax210.c tables. CNVi devices need separate ports.
static const Model ac8260 = {"Intel Wireless-AC 8260", DeviceFamily::Intel8000,
                             "iwlwifi-8000C-36.ucode", nullptr, 36, 31, true, false};
static const Model ax200 = {"Intel Wi-Fi 6 AX200", DeviceFamily::Intel22000,
                            "iwlwifi-cc-a0-77.ucode", nullptr, 77, 512, false, true};
static const Model ax210 = {"Intel Wi-Fi 6E AX210", DeviceFamily::IntelAx210,
                            "iwlwifi-ty-a0-gf-a0-83.ucode", "iwlwifi-ty-a0-gf-a0.pnvm", 83, 512, false, false};

const Model *find_model(uint16_t vendor, uint16_t device, uint16_t subsystem_device)
{
    if (vendor != 0x8086) return nullptr;
    // Upstream maps this particular 24f3 tuple to 8265, which needs another
    // firmware file. The native PCI adapter must supply the subsystem ID.
    if (device == 0x24f3 && subsystem_device == 0) return nullptr;
    switch (device)
    {
    case 0x24f3:
    case 0x24f4: return &ac8260;
    case 0x2723: return &ax200;
    case 0x2725: return &ax210;
    default: return nullptr;
    }
}
}
