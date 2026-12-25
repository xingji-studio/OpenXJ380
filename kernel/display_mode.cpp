#include <efi/boot.h>
#include <efi/efi.h>
#include <efi/fbc.h>
#include <errno.h>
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
EXPORT_SYMBOL(display_mode_set_backend_catalog);
#endif
