// SPDX-License-Identifier: Apache-2.0
#include <cpu/fpu_signal.h>
#include <krlibc.h>

namespace {
constexpr uint32_t MAGIC1 = 0x46505853, MAGIC2 = 0x46505845;
struct Software
{
    uint32_t magic, extended_size;
    uint64_t features;
    uint32_t state_size, padding[7];
};
static_assert(sizeof(Software) == 48, "Linux _fpx_sw_bytes");

Software metadata(const uint8_t *source)
{
    Software result;
    memcpy(&result, source + 464, sizeof(result));
    return result;
}
} // namespace

unsigned fpu_signal_frame_size(const uint8_t *legacy)
{
    Software sw = metadata(legacy);
    if (sw.magic != MAGIC1) return 512;
    if (!fpu_xsave_mask || (sw.features & ~uint64_t(fpu_xsave_mask)) ||
        (sw.state_size != 576 && sw.state_size != 832) || ((sw.features & 4) && sw.state_size < 832) ||
        sw.extended_size != sw.state_size + 4)
        return 0;
    return sw.extended_size;
}

unsigned export_fpu_signal(uint8_t *destination, const fpu_context_t *source)
{
    memset(destination, 0, FPU_SIGNAL_MAX_BYTES);
    // Never expose reserved FXSAVE bytes, including padding in x87 slots.
    memcpy(destination, source->fxsave_area, 32);
    destination[5] = 0;
    for (unsigned i = 0; i < 8; ++i)
        memcpy(destination + 32 + i * 16, source->fxsave_area + 32 + i * 16, 10);
    memcpy(destination + 160, source->fxsave_area + 160, 256);
    if (!fpu_xsave_mask) return 512;
    unsigned state_size = fpu_xsave_mask & 4 ? 832 : 576;
    Software sw         = {MAGIC1, state_size + 4, fpu_xsave_mask, state_size, {}};
    memcpy(destination + 464, &sw, sizeof(sw));
    uint64_t present;
    memcpy(&present, source->fxsave_area + 512, sizeof(present));
    present &= fpu_xsave_mask;
    memcpy(destination + 512, &present, sizeof(present));
    if (present & 4) memcpy(destination + 576, source->fxsave_area + 576, 256);
    memcpy(destination + state_size, &MAGIC2, sizeof(MAGIC2));
    return state_size + 4;
}

bool import_fpu_signal(fpu_context_t *destination, const uint8_t *source, unsigned size)
{
    if (size < 512 || fpu_signal_frame_size(source) != size) return false;
    fpu_context_t clean;
    initialize_fpu_context(&clean);
    uint64_t present = 3;
    if (size > 512)
    {
        Software sw = metadata(source);
        uint32_t magic;
        memcpy(&magic, source + sw.state_size, sizeof(magic));
        memcpy(&present, source + 512, sizeof(present));
        if (magic != MAGIC2 || (present & ~sw.features) || ((present & 4) && sw.state_size < 832)) return false;
        // Compacted images, supervisor state and reserved bits cannot reach XRSTOR.
        for (unsigned i = 520; i < 576; ++i)
            if (source[i]) return false;
        if (present & 4) memcpy(clean.fxsave_area + 576, source + 576, 256);
    }
    memcpy(clean.fxsave_area, source, 416);
    clean.fxsave_area[5] = 0;
    // Only architecturally supported MXCSR bits can be restored from user data.
    uint32_t mxcsr;
    memcpy(&mxcsr, clean.fxsave_area + 24, sizeof(mxcsr));
    mxcsr &= 0xffbf;
    memcpy(clean.fxsave_area + 24, &mxcsr, sizeof(mxcsr));
    if (fpu_xsave_mask) memcpy(clean.fxsave_area + 512, &present, sizeof(present));
    memcpy(destination, &clean, sizeof(clean));
    return true;
}
