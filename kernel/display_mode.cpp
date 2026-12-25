#include <efi/boot.h>
#include <efi/efi.h>
#include <efi/fbc.h>
#include <errno.h>
#ifndef XJ_DISPLAY_MODE_NO_MODULE_EXPORTS
#include <fs/vfs/vfs.h>
#include <krlibc.h>
#include <stdio.h>
#endif
#include <graphics/display_mode.h>
#ifndef XJ_DISPLAY_MODE_NO_MODULE_EXPORTS
#include <dlinker.h>
#endif

extern const FrameBufferConfig *fbc_addr;

extern BOOT_CONFIG *EFI_BC;

namespace
{
static uint32_t g_runtime_available;
static uint32_t g_runtime_current = 0xffffffffU;
static XJDisplayMode g_backend_modes[2][XJ_DISPLAY_MODE_MAX];
static uint32_t      g_backend_mode_count;
static uint32_t      g_backend_mode_active;
static constexpr uint32_t kEdidModeMax = XJ_DISPLAY_MODE_MAX;

// Some VMware firmware revisions expose only the current GOP mode. The SVGA
// runtime backend can still switch among these conservative modes, so keep a
// small fallback catalog for firmware that does not provide a usable list.
struct RuntimeFallbackMode
{
    uint32_t width;
    uint32_t height;
};

static constexpr RuntimeFallbackMode k_runtime_fallback_modes[] = {
    {800, 600}, {1024, 768}, {1280, 720}, {1280, 768}, {1366, 768}, {1600, 900}, {1920, 1080},
};
static constexpr uint32_t k_runtime_fallback_mode_id = 0x80000000U;

static bool runtime_modes_available()
{
    return __atomic_load_n(&g_runtime_available, __ATOMIC_ACQUIRE) != 0;
}

static uint32_t runtime_current_mode()
{
    return __atomic_load_n(&g_runtime_current, __ATOMIC_ACQUIRE);
}

static bool runtime_mode_supported(uint32_t width, uint32_t height)
{
    return width != 0 && height != 0 && width <= 16384 && height <= 16384 &&
           uint64_t(width) * height <= 8U * 1024 * 1024;
}

static bool gop_probe_available()
{
    return EFI_BC != nullptr && (EFI_BC->boot_flags & BOOT_FLAG_GOP_PROBE) != 0 &&
           EFI_BC->gop_probe.version == XJ_GOP_PROBE_VERSION;
}

static bool edid_record_valid(const XJ_GOP_PROBE_EDID &record)
{
    if (record.captured < 128 || record.captured > XJ_GOP_PROBE_EDID_BYTES) return false;
    static constexpr unsigned char kEdidHeader[] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    for (unsigned index = 0; index < sizeof(kEdidHeader); ++index)
        if (record.data[index] != kEdidHeader[index]) return false;
    unsigned checksum = 0;
    for (unsigned index = 0; index < 128; ++index) checksum += record.data[index];
    return (checksum & 0xffU) == 0;
}

static void add_edid_dimensions(uint32_t (*dimensions)[2], uint32_t *count, uint32_t width, uint32_t height)
{
    if (!dimensions || !count || *count >= kEdidModeMax || !width || !height || width > 16384 || height > 16384 ||
        uint64_t(width) * height > 8U * 1024 * 1024)
        return;
    for (uint32_t index = 0; index < *count; ++index)
        if (dimensions[index][0] == width && dimensions[index][1] == height) return;
    dimensions[*count][0] = width;
    dimensions[*count][1] = height;
    ++*count;
}

static void parse_edid_record(const XJ_GOP_PROBE_EDID &record, uint32_t (*dimensions)[2], uint32_t *count)
{
    if (!edid_record_valid(record)) return;

    // Established timings are useful when a monitor omits the corresponding
    // standard-timing entries. Only dimensions are retained because the
    // runtime backend currently changes pixel size, not refresh timing.
    const unsigned char established = record.data[35];
    if (established & (1U << 0)) add_edid_dimensions(dimensions, count, 800, 600);
    if (established & (1U << 1)) add_edid_dimensions(dimensions, count, 800, 600);
    if (established & (1U << 2)) add_edid_dimensions(dimensions, count, 640, 480);
    if (established & (1U << 3)) add_edid_dimensions(dimensions, count, 640, 480);
    if (established & (1U << 4)) add_edid_dimensions(dimensions, count, 640, 480);
    if (established & (1U << 5)) add_edid_dimensions(dimensions, count, 640, 480);
    if (established & (1U << 6)) add_edid_dimensions(dimensions, count, 720, 400);
    if (established & (1U << 7)) add_edid_dimensions(dimensions, count, 720, 400);
    const unsigned char established2 = record.data[36];
    if (established2 & (1U << 0)) add_edid_dimensions(dimensions, count, 1280, 1024);
    if (established2 & (1U << 1)) add_edid_dimensions(dimensions, count, 1024, 768);
    if (established2 & (1U << 2)) add_edid_dimensions(dimensions, count, 1024, 768);
    if (established2 & (1U << 3)) add_edid_dimensions(dimensions, count, 1024, 768);
    if (established2 & (1U << 4)) add_edid_dimensions(dimensions, count, 832, 624);
    if (established2 & (1U << 5)) add_edid_dimensions(dimensions, count, 800, 600);
    if (established2 & (1U << 6)) add_edid_dimensions(dimensions, count, 800, 600);
    if (established2 & (1U << 7)) add_edid_dimensions(dimensions, count, 800, 600);

    // EDID 1.3 standard timings occupy eight two-byte records. The aspect
    // ratio encoding changed in older revisions, so use the conservative 4:3
    // interpretation before revision 3.
    for (unsigned offset = 38; offset < 54; offset += 2)
    {
        const unsigned char horizontal = record.data[offset];
        const unsigned char timing = record.data[offset + 1];
        if ((horizontal == 0x01 && timing == 0x01) || (horizontal == 0x00 && timing == 0x00)) continue;
        const uint32_t width = (uint32_t(horizontal) + 31U) * 8U;
        const unsigned aspect = record.data[19] >= 3 ? (timing >> 6) : 1U;
        uint32_t height = width * 3U / 4U;
        if (aspect == 0) height = width * 10U / 16U;
        else if (aspect == 2) height = width * 4U / 5U;
        else if (aspect == 3) height = width * 9U / 16U;
        add_edid_dimensions(dimensions, count, width, height);
    }

    // Four base-block detailed timing descriptors include the native mode and
    // the common preferred 1920x1080 timing. Pixel clock zero identifies a
    // monitor descriptor rather than a display timing.
    for (unsigned offset = 54; offset + 17 < 126; offset += 18)
    {
        if (record.data[offset] == 0 && record.data[offset + 1] == 0) continue;
        const uint32_t width = uint32_t(record.data[offset + 2]) | uint32_t(record.data[offset + 4] & 0xf0U) << 4;
        const uint32_t height = uint32_t(record.data[offset + 5]) | uint32_t(record.data[offset + 7] & 0xf0U) << 4;
        add_edid_dimensions(dimensions, count, width, height);
    }
}

static uint32_t collect_edid_dimensions(uint32_t (*dimensions)[2])
{
    if (!gop_probe_available() || !dimensions) return 0;
    uint32_t count = 0;
    const XJ_GOP_PROBE_EDID_LIST *lists[] = {&EFI_BC->gop_probe.active, &EFI_BC->gop_probe.discovered};
    for (const XJ_GOP_PROBE_EDID_LIST *list : lists)
    {
        // Prefer the EDID attached to the active GOP, then accept additional
        // valid connectors reported by firmware.
        for (unsigned pass = 0; pass < 2; ++pass)
            for (uint32_t index = 0; index < list->captured && index < XJ_GOP_PROBE_EDIDS; ++index)
                if ((list->edids[index].selected_gop != 0) == (pass == 0))
                    parse_edid_record(list->edids[index], dimensions, &count);
    }
    return count;
}

static bool collect_edid_preferred_dimensions(uint32_t *width, uint32_t *height)
{
    if (!width || !height || !gop_probe_available()) return false;
    const XJ_GOP_PROBE_EDID_LIST *lists[] = {&EFI_BC->gop_probe.active, &EFI_BC->gop_probe.discovered};
    for (const XJ_GOP_PROBE_EDID_LIST *list : lists)
    {
        for (unsigned pass = 0; pass < 2; ++pass)
        {
            for (uint32_t index = 0; index < list->captured && index < XJ_GOP_PROBE_EDIDS; ++index)
            {
                const XJ_GOP_PROBE_EDID &record = list->edids[index];
                if ((record.selected_gop != 0) != (pass == 0) || !edid_record_valid(record)) continue;
                for (unsigned offset = 54; offset + 17 < 126; offset += 18)
                {
                    if (record.data[offset] == 0 && record.data[offset + 1] == 0) continue;
                    const uint32_t candidate_width =
                        uint32_t(record.data[offset + 2]) | uint32_t(record.data[offset + 4] & 0xf0U) << 4;
                    const uint32_t candidate_height =
                        uint32_t(record.data[offset + 5]) | uint32_t(record.data[offset + 7] & 0xf0U) << 4;
                    if (candidate_width && candidate_height && candidate_width <= 16384 && candidate_height <= 16384 &&
                        uint64_t(candidate_width) * candidate_height <= 8U * 1024 * 1024)
                    {
                        *width = candidate_width;
                        *height = candidate_height;
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

static uint32_t edid_mode_count()
{
    uint32_t dimensions[kEdidModeMax][2]{};
    return collect_edid_dimensions(dimensions);
}

static bool edid_mode_at(uint32_t index, XJDisplayMode *mode)
{
    if (!mode) return false;
    uint32_t dimensions[kEdidModeMax][2]{};
    const uint32_t count = collect_edid_dimensions(dimensions);
    if (index >= count) return false;
    *mode = {};
    mode->abi_version = XJ_DISPLAY_MODE_ABI_VERSION;
    mode->struct_size = sizeof(*mode);
    mode->mode_id = 0x20000000U | index;
    mode->flags = XJ_DISPLAY_MODE_VALIDATED;
    mode->source = XJ_DISPLAY_MODE_SOURCE_EDID;
    mode->validation = XJ_DISPLAY_MODE_VALIDATION_EDID;
    mode->width = dimensions[index][0];
    mode->height = dimensions[index][1];
    mode->stride = mode->width;
    mode->pixel_format = fbc_addr != nullptr ? static_cast<uint32_t>(fbc_addr->pixel_format) : 0;
    uint32_t preferred_width = 0, preferred_height = 0;
    if (collect_edid_preferred_dimensions(&preferred_width, &preferred_height) &&
        preferred_width == mode->width && preferred_height == mode->height)
        mode->flags |= XJ_DISPLAY_MODE_PREFERRED;
    return true;
}

static bool gop_mode_valid(const XJ_GOP_PROBE_MODE &mode)
{
    return (mode.query_status & EFI_ERROR_MASK) == 0 && mode.width != 0 && mode.height != 0 &&
           mode.stride >= mode.width && mode.format <= PixelBlueGreenRedReserved8BitPerColor;
}

static bool current_mode_matches(const XJDisplayMode &mode)
{
    const uint32_t runtime_current = runtime_current_mode();
    if (runtime_current != 0xffffffffU) return mode.mode_id == runtime_current;
    if (mode.source == XJ_DISPLAY_MODE_SOURCE_BACKEND)
        return fbc_addr != nullptr && mode.width == fbc_addr->horizontal_resolution &&
               mode.height == fbc_addr->vertical_resolution;
    return fbc_addr != nullptr && mode.width == fbc_addr->horizontal_resolution &&
           mode.height == fbc_addr->vertical_resolution && mode.stride == fbc_addr->pixels_per_scan_line &&
           mode.pixel_format == static_cast<uint32_t>(fbc_addr->pixel_format);
}

static void fill_current_mode(XJDisplayMode *mode)
{
    if (mode == nullptr) return;
    *mode = {};
    mode->abi_version = XJ_DISPLAY_MODE_ABI_VERSION;
    mode->struct_size = sizeof(*mode);
    mode->mode_id = 0;
    mode->flags = XJ_DISPLAY_MODE_BOOT_ONLY;
    mode->source = XJ_DISPLAY_MODE_SOURCE_GOP;
    mode->validation = XJ_DISPLAY_MODE_VALIDATION_FIRMWARE;
    const uint32_t runtime_current = runtime_current_mode();
    if (runtime_current == 0xffffffffU || runtime_current == 0) mode->flags |= XJ_DISPLAY_MODE_CURRENT;
    if (fbc_addr == nullptr) return;
    mode->width = fbc_addr->horizontal_resolution;
    mode->height = fbc_addr->vertical_resolution;
    mode->stride = fbc_addr->pixels_per_scan_line;
    mode->pixel_format = fbc_addr->pixel_format;
    if (runtime_modes_available() && runtime_mode_supported(mode->width, mode->height))
        mode->flags |= XJ_DISPLAY_MODE_RUNTIME;
}

static uint32_t gop_mode_count()
{
    if (!gop_probe_available()) return 0;

    uint32_t count = 0;
    const uint32_t captured = EFI_BC->gop_probe.captured_modes > XJ_GOP_PROBE_MODES
                                  ? XJ_GOP_PROBE_MODES
                                  : EFI_BC->gop_probe.captured_modes;
    for (uint32_t i = 0; i < captured; ++i)
        if (gop_mode_valid(EFI_BC->gop_probe.modes[i])) ++count;
    return count;
}

static bool gop_mode_at(uint32_t index, XJDisplayMode *mode)
{
    if (!gop_probe_available() || mode == nullptr) return false;

    const uint32_t captured = EFI_BC->gop_probe.captured_modes > XJ_GOP_PROBE_MODES
                                  ? XJ_GOP_PROBE_MODES
                                  : EFI_BC->gop_probe.captured_modes;
    uint32_t ordinal = 0;
    for (uint32_t raw = 0; raw < captured; ++raw)
    {
        const XJ_GOP_PROBE_MODE &probe = EFI_BC->gop_probe.modes[raw];
        if (!gop_mode_valid(probe)) continue;
        if (ordinal++ != index) continue;

        *mode = {};
        mode->abi_version = XJ_DISPLAY_MODE_ABI_VERSION;
        mode->struct_size = sizeof(*mode);
        mode->mode_id = raw;
        mode->flags = XJ_DISPLAY_MODE_BOOT_ONLY | XJ_DISPLAY_MODE_VALIDATED;
        mode->source = XJ_DISPLAY_MODE_SOURCE_GOP;
        mode->validation = XJ_DISPLAY_MODE_VALIDATION_FIRMWARE;
        mode->width = probe.width;
        mode->height = probe.height;
        mode->stride = probe.stride;
        mode->pixel_format = probe.format;
        if (current_mode_matches(*mode)) mode->flags |= XJ_DISPLAY_MODE_NATIVE;
        if (runtime_modes_available() && runtime_mode_supported(mode->width, mode->height))
            mode->flags |= XJ_DISPLAY_MODE_RUNTIME;
        if (current_mode_matches(*mode)) mode->flags |= XJ_DISPLAY_MODE_CURRENT;
        return true;
    }
    return false;
}

static bool mode_has_dimensions(uint32_t width, uint32_t height)
{
    const uint32_t count = gop_mode_count();
    for (uint32_t index = 0; index < count; ++index)
    {
        XJDisplayMode mode{};
        if (gop_mode_at(index, &mode) && mode.width == width && mode.height == height) return true;
    }
    if (!gop_probe_available() && fbc_addr != nullptr)
        return fbc_addr->horizontal_resolution == width && fbc_addr->vertical_resolution == height;
    return count == 0 && fbc_addr != nullptr && fbc_addr->horizontal_resolution == width &&
           fbc_addr->vertical_resolution == height;
}

static uint32_t runtime_fallback_mode_count()
{
    if (!runtime_modes_available()) return 0;
    uint32_t count = 0;
    for (const RuntimeFallbackMode &fallback : k_runtime_fallback_modes)
    {
        if (!runtime_mode_supported(fallback.width, fallback.height) ||
            mode_has_dimensions(fallback.width, fallback.height))
            continue;
        ++count;
    }
    return count;
}

static bool runtime_fallback_mode_at(uint32_t index, XJDisplayMode *mode)
{
    if (!runtime_modes_available() || mode == nullptr) return false;
    uint32_t ordinal = 0;
    for (uint32_t raw = 0; raw < sizeof(k_runtime_fallback_modes) / sizeof(k_runtime_fallback_modes[0]); ++raw)
    {
        const RuntimeFallbackMode &fallback = k_runtime_fallback_modes[raw];
        if (!runtime_mode_supported(fallback.width, fallback.height) ||
            mode_has_dimensions(fallback.width, fallback.height))
            continue;
        if (ordinal++ != index) continue;
        *mode = {};
        mode->abi_version = XJ_DISPLAY_MODE_ABI_VERSION;
        mode->struct_size = sizeof(*mode);
        mode->mode_id = k_runtime_fallback_mode_id | raw;
        mode->flags = XJ_DISPLAY_MODE_RUNTIME | XJ_DISPLAY_MODE_CANDIDATE;
        mode->source = XJ_DISPLAY_MODE_SOURCE_GENERATED;
        mode->validation = XJ_DISPLAY_MODE_VALIDATION_NONE;
        mode->width = fallback.width;
        mode->height = fallback.height;
        mode->stride = fallback.width;
        mode->pixel_format = fbc_addr != nullptr ? static_cast<uint32_t>(fbc_addr->pixel_format) : 0;
        if (current_mode_matches(*mode)) mode->flags |= XJ_DISPLAY_MODE_CURRENT;
        return true;
    }
    return false;
}
}

uint32_t display_mode_count()
{
    const uint32_t backend_count = __atomic_load_n(&g_backend_mode_count, __ATOMIC_ACQUIRE);
    if (backend_count) return backend_count;
    uint32_t count = gop_mode_count();
    if (count == 0 && fbc_addr != nullptr) count = 1;
    count += runtime_fallback_mode_count();
    return count > XJ_DISPLAY_MODE_MAX ? XJ_DISPLAY_MODE_MAX : count;
}

int display_mode_get(uint32_t index, XJDisplayMode *mode)
{
    if (mode == nullptr) return -EFAULT;
    if (index >= display_mode_count()) return -EINVAL;

    const uint32_t backend_count = __atomic_load_n(&g_backend_mode_count, __ATOMIC_ACQUIRE);
    if (backend_count)
    {
        if (index >= backend_count) return -EINVAL;
        const uint32_t active = __atomic_load_n(&g_backend_mode_active, __ATOMIC_ACQUIRE) & 1U;
        *mode = g_backend_modes[active][index];
        if (current_mode_matches(*mode)) mode->flags |= XJ_DISPLAY_MODE_CURRENT;
        else mode->flags &= ~XJ_DISPLAY_MODE_CURRENT;
        return 0;
    }

    const uint32_t gop_count = gop_mode_count();
    const bool     has_firmware_fallback = gop_count == 0 && fbc_addr != nullptr;
    if (has_firmware_fallback)
    {
        if (index == 0)
        {
            fill_current_mode(mode);
            return 0;
        }
        --index;
    }
    else if (index < gop_count)
    {
        return gop_mode_at(index, mode) ? 0 : -EINVAL;
    }
    else
    {
        index -= gop_count;
    }
    return runtime_fallback_mode_at(index, mode) ? 0 : -EINVAL;
}

int display_mode_find(uint32_t mode_id, XJDisplayMode *mode)
{
    if (mode == nullptr) return -EFAULT;
    const uint32_t count = display_mode_count();
    for (uint32_t index = 0; index < count; ++index)
    {
        XJDisplayMode candidate{};
        if (display_mode_get(index, &candidate) == 0 && candidate.mode_id == mode_id)
        {
            *mode = candidate;
            return 0;
        }
    }
    return -EINVAL;
}

int display_mode_current(XJDisplayMode *mode)
{
    if (mode == nullptr) return -EFAULT;
    const uint32_t count = display_mode_count();
    for (uint32_t i = 0; i < count; ++i)
    {
        XJDisplayMode candidate{};
        if (display_mode_get(i, &candidate) == 0 && (candidate.flags & XJ_DISPLAY_MODE_CURRENT) != 0)
        {
            *mode = candidate;
            return 0;
        }
    }
    fill_current_mode(mode);
    return fbc_addr != nullptr ? 0 : -ENODEV;
}

void display_mode_set_runtime_available(uint32_t available)
{
    __atomic_store_n(&g_runtime_available, available ? 1U : 0U, __ATOMIC_RELEASE);
    if (!available)
    {
        __atomic_store_n(&g_runtime_current, 0xffffffffU, __ATOMIC_RELEASE);
        __atomic_store_n(&g_backend_mode_count, 0U, __ATOMIC_RELEASE);
    }
}

int display_mode_set_current(uint32_t mode_id)
{
    XJDisplayMode mode{};
    if (display_mode_find(mode_id, &mode) < 0) return -EINVAL;
    __atomic_store_n(&g_runtime_current, mode_id, __ATOMIC_RELEASE);
    return 0;
}

uint32_t display_mode_get_edid_mode_count()
{
    return edid_mode_count();
}

int display_mode_get_edid_mode(uint32_t index, XJDisplayMode *mode)
{
    if (!mode) return -EFAULT;
    return edid_mode_at(index, mode) ? 0 : -EINVAL;
}

#ifndef XJ_DISPLAY_MODE_NO_MODULE_EXPORTS
namespace
{
constexpr const char *kDisplayModeConfigPath = "/config/graphics/display.conf";
constexpr size_t      kDisplayModeConfigMax = 256;

static bool display_mode_regular_file(vfs_node_t node)
{
    return node != nullptr && !(node->type & (file_dir | file_symlink | file_block)) && !node->linkto;
}

static bool display_mode_directory(vfs_node_t node)
{
    return node != nullptr && (node->type & file_dir) && !(node->type & file_symlink) && !node->linkto;
}

static int parse_display_mode_config(const char *text, size_t length, uint32_t *width, uint32_t *height,
                                     uint32_t *is_default)
{
    if (!text || !width || !height || !is_default || length == 0 || length >= kDisplayModeConfigMax) return -EINVAL;
    *width = *height = 0;
    *is_default = 0;
    bool have_mode = false, have_width = false, have_height = false;
    size_t offset = 0;
    while (offset < length)
    {
        size_t end = offset;
        while (end < length && text[end] != '\n' && text[end] != '\r') ++end;
        const size_t line_length = end - offset;
        if (line_length >= 64) return -E2BIG;
        char line[64] = {};
        memcpy(line, text + offset, line_length);
        if (line_length >= 5 && !strncmp(line, "mode=", 5))
        {
            const char *value = line + 5;
            if (!strcmp(value, "default")) *is_default = 1;
            else if (!strcmp(value, "fixed")) *is_default = 0;
            else return -EINVAL;
            have_mode = true;
        }
        else if (line_length == 9 && !strncmp(line, "version=1", 9))
        {
            // The version is fixed for this small text format.
        }
        else if (line_length >= 6 && !strncmp(line, "width=", 6))
        {
            const int value = atoi(line + 6);
            if (value <= 0 || value > 16384) return -EINVAL;
            *width = static_cast<uint32_t>(value);
            have_width = true;
        }
        else if (line_length >= 7 && !strncmp(line, "height=", 7))
        {
            const int value = atoi(line + 7);
            if (value <= 0 || value > 16384) return -EINVAL;
            *height = static_cast<uint32_t>(value);
            have_height = true;
        }
        else if (line_length != 0 && line[0] != '#')
            return -EINVAL;
        while (end < length && (text[end] == '\n' || text[end] == '\r')) ++end;
        offset = end;
    }
    if (!have_mode || !have_width || !have_height || uint64_t(*width) * *height > 8U * 1024 * 1024) return -EINVAL;
    return 0;
}
}

int display_mode_load_persistent(uint32_t *width, uint32_t *height, uint32_t *is_default)
{
    if (!width || !height || !is_default) return -EFAULT;
    vfs_node_t node = vfs_open(kDisplayModeConfigPath);
    if (!node) return -ENOENT;
    if (!display_mode_regular_file(node) || node->size == 0 || node->size >= kDisplayModeConfigMax)
    {
        vfs_close(node);
        return -EINVAL;
    }
    char text[kDisplayModeConfigMax] = {};
    const size_t bytes = vfs_read(node, text, 0, node->size);
    vfs_close(node);
    if (bytes == 0 || bytes >= kDisplayModeConfigMax) return -EIO;
    return parse_display_mode_config(text, bytes, width, height, is_default);
}

int display_mode_save_persistent(uint32_t width, uint32_t height, uint32_t is_default)
{
    if (!width || !height || width > 16384 || height > 16384 || uint64_t(width) * height > 8U * 1024 * 1024)
        return -EINVAL;

    vfs_node_t directory = vfs_open("/config/graphics");
    if (!display_mode_directory(directory))
    {
        if (directory) vfs_close(directory);
        if (vfs_mkdir("/config/graphics") != 0) return -EIO;
        directory = vfs_open("/config/graphics");
    }
    if (!display_mode_directory(directory))
    {
        if (directory) vfs_close(directory);
        return -EIO;
    }
    vfs_close(directory);

    char text[128];
    const int length = snprintf(text, sizeof(text), "version=1\nmode=%s\nwidth=%u\nheight=%u\n",
                                is_default ? "default" : "fixed", width, height);
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(text)) return -E2BIG;
    vfs_node_t node = vfs_open(kDisplayModeConfigPath);
    if (!node && vfs_mkfile(kDisplayModeConfigPath) == 0) node = vfs_open(kDisplayModeConfigPath);
    if (!display_mode_regular_file(node))
    {
        if (node) vfs_close(node);
        return -EIO;
    }
    const bool ok = vfs_resize(node, 0) == 0 && vfs_resize(node, length) == 0 &&
                    vfs_write(node, text, 0, static_cast<size_t>(length)) == static_cast<size_t>(length);
    vfs_close(node);
    if (!ok) return -EIO;
    return 0;
}
#endif

void display_mode_set_backend_catalog(const XJDisplayMode *modes, uint32_t count)
{
    if (modes == nullptr || count == 0)
    {
        __atomic_store_n(&g_runtime_current, 0xffffffffU, __ATOMIC_RELEASE);
        __atomic_store_n(&g_backend_mode_count, 0U, __ATOMIC_RELEASE);
        return;
    }
    // Provider publication follows a hardware query or a completed recovery.
    // Re-evaluate the current record from the active framebuffer instead of
    // carrying a stale mode id from the previous provider generation.
    __atomic_store_n(&g_runtime_current, 0xffffffffU, __ATOMIC_RELEASE);
    const uint32_t active = __atomic_load_n(&g_backend_mode_active, __ATOMIC_RELAXED) & 1U;
    const uint32_t publish = active ^ 1U;
    uint32_t valid_count = 0;
    for (uint32_t index = 0; index < count && valid_count < XJ_DISPLAY_MODE_MAX; ++index)
    {
        const XJDisplayMode &candidate = modes[index];
        if (candidate.width == 0 || candidate.height == 0 || candidate.stride < candidate.width ||
            candidate.width > 16384 || candidate.height > 16384 ||
            uint64_t(candidate.width) * candidate.height > 8U * 1024 * 1024 ||
            candidate.pixel_format > PixelBlueGreenRedReserved8BitPerColor)
            continue;
        g_backend_modes[publish][valid_count] = candidate;
        g_backend_modes[publish][valid_count].abi_version = XJ_DISPLAY_MODE_ABI_VERSION;
        g_backend_modes[publish][valid_count].struct_size = sizeof(XJDisplayMode);
        g_backend_modes[publish][valid_count].flags &= ~(XJ_DISPLAY_MODE_BOOT_ONLY | XJ_DISPLAY_MODE_CANDIDATE);
        g_backend_modes[publish][valid_count].flags |= XJ_DISPLAY_MODE_RUNTIME | XJ_DISPLAY_MODE_VALIDATED;
        g_backend_modes[publish][valid_count].source = XJ_DISPLAY_MODE_SOURCE_BACKEND;
        g_backend_modes[publish][valid_count].validation = XJ_DISPLAY_MODE_VALIDATION_BACKEND;
        ++valid_count;
    }
    if (valid_count == 0)
    {
        __atomic_store_n(&g_backend_mode_count, 0U, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&g_backend_mode_active, publish, __ATOMIC_RELEASE);
    __atomic_store_n(&g_backend_mode_count, valid_count, __ATOMIC_RELEASE);
}

#ifndef XJ_DISPLAY_MODE_NO_MODULE_EXPORTS
EXPORT_SYMBOL(display_mode_count);
EXPORT_SYMBOL(display_mode_get);
EXPORT_SYMBOL(display_mode_find);
EXPORT_SYMBOL(display_mode_current);
EXPORT_SYMBOL(display_mode_set_runtime_available);
EXPORT_SYMBOL(display_mode_set_current);
EXPORT_SYMBOL(display_mode_get_edid_mode_count);
EXPORT_SYMBOL(display_mode_get_edid_mode);
EXPORT_SYMBOL(display_mode_load_persistent);
EXPORT_SYMBOL(display_mode_save_persistent);
EXPORT_SYMBOL(display_mode_set_backend_catalog);
#endif
