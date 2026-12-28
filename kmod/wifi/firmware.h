// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "models.h"
#include <stdint.h>
#if __has_include(<stddef.h>)
#include <stddef.h>
#endif

namespace wifi
{
constexpr size_t MAX_FIRMWARE_BYTES = 16 * 1024 * 1024;
constexpr unsigned MAX_FIRMWARE_SECTIONS = 64;
constexpr uint32_t CPU_SEPARATOR = 0xffffccccU;
constexpr uint32_t PAGING_SEPARATOR = 0xaaaabbbbU;

enum class FirmwareError
{
    None,
    InvalidArgument,
    TooLarge,
    InvalidHeader,
    Truncated,
    InvalidTlv,
    TooManySections,
    UnsupportedLayout,
    UnsupportedApi,
    MissingImage,
};

enum class ImageType : unsigned
{
    Runtime,
    Init,
    Wowlan,
};

struct FirmwareSection
{
    uint32_t offset;
    uint32_t length;
    const uint8_t *data;
};

struct FirmwareImage
{
    FirmwareSection sections[MAX_FIRMWARE_SECTIONS];
    unsigned count;
};

struct FirmwareCalibration
{
    uint32_t flow_trigger;
    uint32_t event_trigger;
};

struct FirmwareView
{
    FirmwareImage images[3];
    FirmwareCalibration calibration[3];
    uint32_t version;
    uint32_t build;
    uint32_t version_components[3];
    uint32_t flags;
    uint32_t phy_config;
    uint32_t cpus;
    uint32_t paging_bytes;
    uint32_t scan_channels;
    uint32_t api[8];
    uint32_t capabilities[16];
    const uint8_t *command_versions;
    uint32_t command_version_count;
};

// Views borrow the entire file buffer, which must remain pinned until all
// firmware downloads and command-version lookups have finished. Errors leave
// *out empty; no partial view can reach the hardware.
FirmwareError parse_firmware(const void *data, size_t bytes, bool require_init, FirmwareView *out);
// Production loading additionally requires the exact API selected by models.cpp.
FirmwareError parse_firmware(const void *data, size_t bytes, const Model &model, FirmwareView *out);
const char *firmware_error_string(FirmwareError error);
}
