// SPDX-License-Identifier: Apache-2.0
#include "../kmod/wifi/firmware.h"
#include "../kmod/wifi/models.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

using namespace wifi;
using Bytes = std::vector<uint8_t>;

static void word(Bytes &bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) bytes.push_back(uint8_t(value >> (i * 8)));
}

static Bytes header()
{
    Bytes bytes(88);
    bytes[4] = 0x49;
    bytes[5] = 0x57;
    bytes[6] = 0x4c;
    bytes[7] = 0x0a;
    return bytes;
}

static void tlv(Bytes &bytes, uint32_t type, const Bytes &data)
{
    word(bytes, type);
    word(bytes, uint32_t(data.size()));
    bytes.insert(bytes.end(), data.begin(), data.end());
    while (bytes.size() % 4) bytes.push_back(0);
}

static Bytes words(std::initializer_list<uint32_t> values)
{
    Bytes bytes;
    for (uint32_t value : values) word(bytes, value);
    return bytes;
}

static void valid_views(const Bytes &bytes, bool require_init)
{
    FirmwareView view;
    FirmwareError result = parse_firmware(bytes.data(), bytes.size(), require_init, &view);
    if (result != FirmwareError::None)
    {
        assert(view.images[0].count == 0 && view.command_versions == nullptr);
        return;
    }
    for (const auto &image : view.images)
        for (unsigned i = 0; i < image.count; ++i)
        {
            const auto &section = image.sections[i];
            assert(section.data >= bytes.data() && section.data <= bytes.data() + bytes.size());
            assert(section.length <= size_t(bytes.data() + bytes.size() - section.data));
        }
}

static void boundaries()
{
    FirmwareView view;
    assert(parse_firmware(nullptr, 0, true, &view) == FirmwareError::InvalidArgument);
    assert(parse_firmware(nullptr, 0, true, nullptr) == FirmwareError::InvalidArgument);
    auto bytes = header();
    assert(parse_firmware(bytes.data(), MAX_FIRMWARE_BYTES + 1, true, &view) == FirmwareError::TooLarge);
    assert(parse_firmware(bytes.data(), bytes.size(), false, &view) == FirmwareError::MissingImage);
    tlv(bytes, 19, words({0x1000, 0x08070605, 0x04030201}));
    assert(parse_firmware(bytes.data(), bytes.size(), false, &view) == FirmwareError::None);
    assert(parse_firmware(bytes.data(), bytes.size(), true, &view) == FirmwareError::MissingImage);
    tlv(bytes, 20, words({0x800000, 0x11223344}));
    tlv(bytes, 27, words({2}));
    tlv(bytes, 22, words({1, 0x1234, 0x5678}));
    tlv(bytes, 23, words({0xabcdef}));
    tlv(bytes, 29, words({1, 0x80000001}));
    tlv(bytes, 30, words({0, 3}));
    tlv(bytes, 30, words({0xffffffff, 0xffffffff}));
    tlv(bytes, 31, words({110}));
    tlv(bytes, 32, words({32768}));
    tlv(bytes, 36, words({36, 0xabcdef01, 0}));
    tlv(bytes, 48, {1, 2, 3, 4});
    tlv(bytes, 0xfedcba98, {1});
    assert(parse_firmware(bytes.data(), bytes.size(), true, &view) == FirmwareError::None);
    assert(view.images[0].count == 1 && view.images[1].count == 1 && view.cpus == 2);
    assert(view.images[0].sections[0].offset == 0x1000 && view.images[0].sections[0].length == 8);
    assert(view.calibration[1].flow_trigger == 0x1234 && view.calibration[1].event_trigger == 0x5678);
    assert(view.phy_config == 0xabcdef && view.api[1] == 0x80000001 && view.capabilities[0] == 3);
    assert(view.scan_channels == 110 && view.paging_bytes == 32768 && view.command_version_count == 1);
    for (size_t n = 0; n <= bytes.size(); ++n)
    {
        Bytes prefix(bytes.begin(), bytes.begin() + n);
        valid_views(prefix, true);
    }
    Bytes unaligned(1, 0xff);
    unaligned.insert(unaligned.end(), bytes.begin(), bytes.end());
    assert(parse_firmware(unaligned.data() + 1, bytes.size(), true, &view) == FirmwareError::None);

    Bytes bad = header();
    word(bad, 19); word(bad, 0xffffffff);
    assert(parse_firmware(bad.data(), bad.size(), false, &view) == FirmwareError::Truncated);
    bad = header(); word(bad, 19); word(bad, 5); word(bad, 0x1000); bad.push_back(1);
    assert(parse_firmware(bad.data(), bad.size(), false, &view) == FirmwareError::Truncated);
    bad = header(); tlv(bad, 19, words({CPU_SEPARATOR}));
    assert(parse_firmware(bad.data(), bad.size(), false, &view) == FirmwareError::MissingImage);
    bad = header(); tlv(bad, 19, words({0xfffffffe, 1}));
    assert(parse_firmware(bad.data(), bad.size(), false, &view) == FirmwareError::InvalidTlv);
    bad = header();
    for (unsigned n = 0; n <= MAX_FIRMWARE_SECTIONS; ++n) tlv(bad, 19, words({0x1000, 1}));
    assert(parse_firmware(bad.data(), bad.size(), false, &view) == FirmwareError::TooManySections);
    for (const auto &value : {words({0}), words({3})})
    {
        bad = bytes; tlv(bad, 27, value);
        assert(parse_firmware(bad.data(), bad.size(), true, &view) == FirmwareError::UnsupportedLayout);
    }
    for (uint32_t value : {1U, 1024U * 1024 + 4096})
    {
        bad = bytes; tlv(bad, 32, words({value}));
        assert(parse_firmware(bad.data(), bad.size(), true, &view) == FirmwareError::UnsupportedLayout);
    }
    bad = bytes; tlv(bad, 48, {});
    assert(parse_firmware(bad.data(), bad.size(), true, &view) == FirmwareError::InvalidTlv);
    uint32_t random = 0x37198bad;
    for (unsigned n = 0; n < 10000; ++n)
    {
        bad = bytes;
        for (unsigned k = 0; k < 4; ++k)
        {
            random ^= random << 13; random ^= random >> 17; random ^= random << 5;
            bad[random % bad.size()] = uint8_t(random >> 16);
        }
        valid_views(bad, true);
    }
    assert(!find_model(0x10ec, 0x24f3) && !find_model(0x8086, 0x1234));
    assert(find_model(0x8086, 0x24f3)->separate_init_image);
    assert(find_model(0x8086, 0x24f4) == find_model(0x8086, 0x24f3));
    assert(find_model(0x8086, 0x2723)->family == DeviceFamily::Intel22000);
    assert(find_model(0x8086, 0x2725)->pnvm != nullptr);
    assert(parse_firmware(bytes.data(), bytes.size(), *find_model(0x8086, 0x24f3), &view) ==
           FirmwareError::UnsupportedApi);
    bytes[72] = 36;
    assert(parse_firmware(bytes.data(), bytes.size(), *find_model(0x8086, 0x24f3), &view) == FirmwareError::None);
}

int main(int argc, char **argv)
{
    if (argc == 1)
    {
        boundaries();
        std::puts("firmware boundaries, truncation, mutations and model matching: ok");
        return 0;
    }
    for (int i = 1; i < argc; ++i)
    {
        std::ifstream stream(argv[i], std::ios::binary);
        if (!stream) return 2;
        Bytes bytes(std::istreambuf_iterator<char>(stream), {});
        FirmwareView view;
        const Model *model = find_model(0x8086, std::strstr(argv[i], "8000C") ? 0x24f3
                                              : std::strstr(argv[i], "cc-a0") ? 0x2723 : 0x2725);
        auto error = parse_firmware(bytes.data(), bytes.size(), *model, &view);
        std::printf("%s: %s; header=%08x version=%u.%08x.%u runtime=%u init=%u cpus=%u paging=%u\n",
                    argv[i], firmware_error_string(error), view.version, view.version_components[0],
                    view.version_components[1], view.version_components[2], view.images[0].count,
                    view.images[1].count, view.cpus, view.paging_bytes);
        if (error != FirmwareError::None) return 1;
    }
    return 0;
}
