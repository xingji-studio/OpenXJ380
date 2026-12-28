#pragma once
// SPDX-License-Identifier: Apache-2.0

#include <stdint.h>

struct AcpiBatterySnapshot
{
    bool     available;
    bool     present;
    bool     valid;
    bool     charging;
    bool     discharging;
    uint32_t battery_count;
    uint32_t percent;
    uint64_t updated_ns;
};

// Start after namespace/EC initialization, on the BSP with scheduling enabled.
// Battery failure is optional and must not disable the existing power backend.
void acpi_battery_start();

// Stop new AML evaluations and drain the worker before preparing a sleep state.
bool acpi_battery_stop();

// These only copy cached state; neither function evaluates firmware methods.
void   acpi_battery_get_snapshot(AcpiBatterySnapshot *snapshot);
size_t acpi_battery_format_status(char *buffer, size_t capacity);
