// SPDX-License-Identifier: Apache-2.0
#include "firmware.h"

namespace wifi
{
namespace format
{
using u8 = uint8_t;
using __le32 = uint32_t;
using __le64 = uint64_t;
#include "upstream/fw-format.h"
static_assert(sizeof(iwl_tlv_ucode_header) == 88, "Intel firmware file header ABI");
}

static uint32_t read32(const uint8_t *data)
{
    return uint32_t(data[0]) | uint32_t(data[1]) << 8 | uint32_t(data[2]) << 16 | uint32_t(data[3]) << 24;
}

static FirmwareError add_section(FirmwareImage &image, const uint8_t *data, uint32_t bytes)
{
    if (bytes < 4) return FirmwareError::InvalidTlv;
    if (image.count == MAX_FIRMWARE_SECTIONS) return FirmwareError::TooManySections;
    uint32_t offset = read32(data), length = bytes - 4;
    if (offset != CPU_SEPARATOR && offset != PAGING_SEPARATOR &&
        (!length || length > uint32_t(-1) - offset))
        return FirmwareError::InvalidTlv;
    image.sections[image.count++] = {offset, length, data + 4};
    return FirmwareError::None;
}

static bool has_code(const FirmwareImage &image)
{
    for (unsigned i = 0; i < image.count; ++i)
        if (image.sections[i].offset != CPU_SEPARATOR && image.sections[i].offset != PAGING_SEPARATOR) return true;
    return false;
}

FirmwareError parse_firmware(const void *data, size_t bytes, bool require_init, FirmwareView *out)
{
    using namespace format;
    if (!out) return FirmwareError::InvalidArgument;
    *out = {};
    if (!data) return FirmwareError::InvalidArgument;
    if (bytes > MAX_FIRMWARE_BYTES) return FirmwareError::TooLarge;
    if (bytes < sizeof(iwl_tlv_ucode_header)) return FirmwareError::Truncated;
    const auto *raw = static_cast<const uint8_t *>(data);
    if (read32(raw) || read32(raw + 4) != IWL_TLV_UCODE_MAGIC) return FirmwareError::InvalidHeader;

    FirmwareView parsed = {};
    parsed.version = read32(raw + __builtin_offsetof(iwl_tlv_ucode_header, ver));
    parsed.build = read32(raw + __builtin_offsetof(iwl_tlv_ucode_header, build));
    parsed.cpus = 1;
    parsed.scan_channels = 40;
    bool versions_seen = false;
    size_t cursor = sizeof(iwl_tlv_ucode_header);
    while (cursor < bytes)
    {
        if (bytes - cursor < 8) return FirmwareError::Truncated;
        uint32_t type = read32(raw + cursor), length = read32(raw + cursor + 4);
        cursor += 8;
        // Check the padded length as well as the payload. In particular, a
        // UINT32_MAX TLV length must never wrap the cursor back into the file.
        size_t padded = size_t(length) + ((4U - (length & 3U)) & 3U);
        if (padded > bytes - cursor) return FirmwareError::Truncated;
        const uint8_t *payload = raw + cursor;
        cursor += padded;
        FirmwareError error = FirmwareError::None;
        switch (type)
        {
        case IWL_UCODE_TLV_SEC_RT:
        case IWL_UCODE_TLV_SECURE_SEC_RT:
            error = add_section(parsed.images[unsigned(ImageType::Runtime)], payload, length);
            break;
        case IWL_UCODE_TLV_SEC_INIT:
        case IWL_UCODE_TLV_SECURE_SEC_INIT:
            error = add_section(parsed.images[unsigned(ImageType::Init)], payload, length);
            break;
        case IWL_UCODE_TLV_SEC_WOWLAN:
        case IWL_UCODE_TLV_SECURE_SEC_WOWLAN:
            error = add_section(parsed.images[unsigned(ImageType::Wowlan)], payload, length);
            break;
        case IWL_UCODE_TLV_FLAGS:
            if (length < 4 || length % 4) return FirmwareError::InvalidTlv;
            parsed.flags = read32(payload);
            break;
        case IWL_UCODE_TLV_NUM_OF_CPU:
            if (length != 4) return FirmwareError::InvalidTlv;
            parsed.cpus = read32(payload);
            if (parsed.cpus != 1 && parsed.cpus != 2) return FirmwareError::UnsupportedLayout;
            break;
        case IWL_UCODE_TLV_PHY_SKU:
            if (length != 4) return FirmwareError::InvalidTlv;
            parsed.phy_config = read32(payload);
            break;
        case IWL_UCODE_TLV_DEF_CALIB:
        {
            if (length != 12) return FirmwareError::InvalidTlv;
            uint32_t image = read32(payload);
            if (image >= 3) return FirmwareError::UnsupportedLayout;
            parsed.calibration[image] = {read32(payload + 4), read32(payload + 8)};
            break;
        }
        case IWL_UCODE_TLV_API_CHANGES_SET:
        case IWL_UCODE_TLV_ENABLED_CAPABILITIES:
        {
            if (length != 8) return FirmwareError::InvalidTlv;
            uint32_t index = read32(payload), value = read32(payload + 4);
            // Unknown high capability bits describe features this fixed driver
            // does not advertise. Never index beyond the local bitmaps.
            if (type == IWL_UCODE_TLV_API_CHANGES_SET && index < 8) parsed.api[index] |= value;
            if (type == IWL_UCODE_TLV_ENABLED_CAPABILITIES && index < 16) parsed.capabilities[index] |= value;
            break;
        }
        case IWL_UCODE_TLV_PAGING:
            if (length != 4) return FirmwareError::InvalidTlv;
            parsed.paging_bytes = read32(payload);
            if (parsed.paging_bytes > 1024 * 1024 || parsed.paging_bytes % 4096)
                return FirmwareError::UnsupportedLayout;
            break;
        case IWL_UCODE_TLV_N_SCAN_CHANNELS:
            if (length != 4) return FirmwareError::InvalidTlv;
            parsed.scan_channels = read32(payload);
            if (!parsed.scan_channels || parsed.scan_channels > 256) return FirmwareError::UnsupportedLayout;
            break;
        case IWL_UCODE_TLV_FW_VERSION:
            if (length != 12) return FirmwareError::InvalidTlv;
            for (unsigned i = 0; i < 3; ++i) parsed.version_components[i] = read32(payload + i * 4);
            break;
        case IWL_UCODE_TLV_CMD_VERSIONS:
            if (versions_seen || length % 4 || length / 4 > 1024) return FirmwareError::InvalidTlv;
            parsed.command_versions = payload;
            parsed.command_version_count = length / 4;
            versions_seen = true;
            break;
        default:
            // Debugging, WoWLAN auxiliaries and future optional metadata do
            // not change the executable section transport.
            break;
        }
        if (error != FirmwareError::None) return error;
    }
    if (!has_code(parsed.images[unsigned(ImageType::Runtime)]) ||
        (require_init && !has_code(parsed.images[unsigned(ImageType::Init)])))
        return FirmwareError::MissingImage;
    *out = parsed;
    return FirmwareError::None;
}

FirmwareError parse_firmware(const void *data, size_t bytes, const Model &model, FirmwareView *out)
{
    auto error = parse_firmware(data, bytes, model.separate_init_image, out);
    if (error != FirmwareError::None) return error;
    // The three pinned firmware series use the new header format: ver is the
    // API number (36, 77 or 83), not the old major/minor/API/serial packing.
    if (out->version != model.firmware_api)
    {
        *out = {};
        return FirmwareError::UnsupportedApi;
    }
    return FirmwareError::None;
}

const char *firmware_error_string(FirmwareError error)
{
    switch (error)
    {
    case FirmwareError::None: return "ok";
    case FirmwareError::InvalidArgument: return "invalid argument";
    case FirmwareError::TooLarge: return "firmware exceeds size limit";
    case FirmwareError::InvalidHeader: return "invalid Intel firmware header";
    case FirmwareError::Truncated: return "truncated firmware or TLV padding";
    case FirmwareError::InvalidTlv: return "invalid firmware TLV";
    case FirmwareError::TooManySections: return "too many firmware sections";
    case FirmwareError::UnsupportedLayout: return "unsupported firmware layout";
    case FirmwareError::UnsupportedApi: return "firmware API does not match the fixed driver version";
    case FirmwareError::MissingImage: return "required executable image missing";
    }
    return "unknown firmware error";
}
}
