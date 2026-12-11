#include "boot_debug_color.h"
#include <krlibc.h>
#include <proto.hpp>

extern const uint8_t _binary___font_hankaku_bin_start;

#if DEVELOP_MODE_BOOT_DEBUG_COLOR == 1
namespace boot_debug {
namespace {

constexpr uint32_t COLUMNS    = 16;
constexpr uint32_t STEP_COUNT = static_cast<uint32_t>(Step::Count);
constexpr uint32_t ROWS       = (STEP_COUNT + COLUMNS - 1) / COLUMNS;
constexpr uint32_t BACKGROUND = 0x000d1223;
constexpr uint32_t PENDING    = 0x00252b3b;
constexpr uint32_t SKIPPED    = 0x006c7080;
constexpr bool     SHOW_BOOT_PROGRESS = BUILD_EDITION == DEBUG_VERSION;

enum class Cell : uint8_t { Pending, Entered, Returned, Skipped };
static Cell steps[STEP_COUNT];
static FrameBufferConfig root_framebuffer;
static char root_previous[160], root_current[160], root_phase[80];
static int root_error;

struct Layout
{
    uint32_t cell;
    uint32_t gap;
    uint32_t margin;
    uint32_t height;
};

static Layout layout_for(const FrameBufferConfig &fbc)
{
    if (fbc.frame_buffer == nullptr || fbc.horizontal_resolution == 0 || fbc.vertical_resolution < 32 ||
        fbc.pixels_per_scan_line < fbc.horizontal_resolution ||
        (fbc.pixel_format != kRGBR && fbc.pixel_format != kBGRR))
        return {};

    // FrameBufferConfig has no allocation length. Check the declared visible
    // rectangle and address arithmetic without assuming tightly packed rows.
    uintptr_t address = reinterpret_cast<uintptr_t>(fbc.frame_buffer);
    uintptr_t maximum = ~static_cast<uintptr_t>(0);
    uint64_t last_pixel = static_cast<uint64_t>(fbc.vertical_resolution - 1) * fbc.pixels_per_scan_line +
                          fbc.horizontal_resolution - 1;
    if (address > maximum - 3 || last_pixel > (maximum - address - 3) / 4) return {};

    for (uint32_t cell = 16; cell >= 2; cell /= 2)
    {
        uint32_t gap    = cell / 4;
        uint32_t margin = gap * 2;
        uint32_t width  = margin * 2 + COLUMNS * cell + (COLUMNS - 1) * gap;
        uint32_t height = margin * 2 + ROWS * cell + (ROWS - 1) * gap;
        // Match the console's 16-pixel text rows and leave at least one row.
        height = (height + 15) & ~15U;
        if (width <= fbc.horizontal_resolution && height <= fbc.vertical_resolution - 16)
            return {cell, gap, margin, height};
    }
    return {};
}

static uint32_t step_color(Step step)
{
    if (step <= Step::Console) return 0x00e8edf2;
    if (step <= Step::Apic) return 0x0000cfe8;
    if (step <= Step::Heap) return 0x004d88ff;
    if (step <= Step::Rng) return 0x0031d67b;
    if (step <= Step::Mouse) return 0x00ff9b32;
    if (step <= Step::XhciWorkers) return 0x00b878ff;
    if (step <= Step::Stdio) return 0x00f4d35e;
    if (step <= Step::LoadModules) return 0x00ff69b4;
    if (step <= Step::SerialRuntime) return 0x002de2c3;
    if (step == Step::BootLogo) return 0x006aabff;
    if (step == Step::InputMethod) return 0x007ef5a6;
    if (step == Step::AudioRuntime) return 0x0054eaf8;
    return 0x00fafafa;
}

static void fill(const FrameBufferConfig &fbc, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                 uint32_t color)
{
    if (x >= fbc.horizontal_resolution || y >= fbc.vertical_resolution) return;
    if (width > fbc.horizontal_resolution - x) width = fbc.horizontal_resolution - x;
    if (height > fbc.vertical_resolution - y) height = fbc.vertical_resolution - y;
    uint8_t red   = static_cast<uint8_t>(color >> 16);
    uint8_t green = static_cast<uint8_t>(color >> 8);
    uint8_t blue  = static_cast<uint8_t>(color);
    for (uint32_t row = 0; row < height; ++row)
    {
        volatile uint8_t *pixel = fbc.frame_buffer +
                                  (static_cast<uint64_t>(y + row) * fbc.pixels_per_scan_line + x) * 4;
        for (uint32_t column = 0; column < width; ++column)
        {
            pixel[0] = fbc.pixel_format == kRGBR ? red : blue;
            pixel[1] = green;
            pixel[2] = fbc.pixel_format == kRGBR ? blue : red;
            pixel[3] = 0;
            pixel += 4;
        }
    }
}

static void paint(const FrameBufferConfig &fbc, const Layout &layout, Step step, uint32_t width, uint32_t color)
{
    uint32_t slot = static_cast<uint32_t>(step);
    uint32_t x    = layout.margin + (slot % COLUMNS) * (layout.cell + layout.gap);
    uint32_t y    = layout.margin + (slot / COLUMNS) * (layout.cell + layout.gap);
    fill(fbc, x, y, width, layout.cell, color);
}

static void paint_step(const FrameBufferConfig &fbc, const Layout &layout, uint32_t slot)
{
    const Step step = static_cast<Step>(slot);
    switch (steps[slot])
    {
    case Cell::Pending:
        paint(fbc, layout, step, layout.cell, PENDING);
        break;
    case Cell::Entered:
        paint(fbc, layout, step, layout.cell, PENDING);
        paint(fbc, layout, step, layout.cell / 2, step_color(step));
        break;
    case Cell::Returned:
        paint(fbc, layout, step, layout.cell, step_color(step));
        break;
    case Cell::Skipped:
        paint(fbc, layout, step, layout.cell, SKIPPED);
        break;
    }
}

static uint32_t draw_steps(const FrameBufferConfig &fbc)
{
    const Layout layout = layout_for(fbc);
    if (!layout.cell) return 0;
    // BSP-only, bounded, allocation-free stores: usable before CPU/heap setup.
    // No console or graphics locks are acquired, even with the boot gate shut.
    fill(fbc, 0, 0, fbc.horizontal_resolution, layout.height, BACKGROUND);
    for (uint32_t slot = 0; slot < STEP_COUNT; ++slot)
        paint_step(fbc, layout, slot);
    __asm__ volatile("sfence" ::: "memory");
    return layout.height;
}

static void update_steps(const FrameBufferConfig &fbc, Step first, Step last, Cell state)
{
    if (first > last || last >= Step::Count) return;
    const Layout layout = SHOW_BOOT_PROGRESS ? layout_for(fbc) : Layout{};
    for (uint32_t slot = static_cast<uint32_t>(first); slot <= static_cast<uint32_t>(last); ++slot)
    {
        steps[slot] = state;
        if (layout.cell) paint_step(fbc, layout, slot);
    }
    if (layout.cell) __asm__ volatile("sfence" ::: "memory");
}

} // namespace

uint32_t reserved_height(const FrameBufferConfig &fbc)
{
    return SHOW_BOOT_PROGRESS ? layout_for(fbc).height : 0;
}

uint32_t show_failure(const FrameBufferConfig &fbc)
{
    return draw_steps(fbc);
}

void initialize(const FrameBufferConfig &fbc)
{
    for (auto &step : steps) step = Cell::Pending;
    root_framebuffer = fbc;
    root_previous[0] = root_current[0] = root_phase[0] = 0;
    root_error = 0;
    if (SHOW_BOOT_PROGRESS) draw_steps(fbc);
}

void root_status(const char *phase, int error, uint64_t completed, uint64_t total)
{
    if (!phase) return;
    if (strcmp(root_phase, phase) || root_error != error)
    {
        memcpy(root_previous, root_current, sizeof(root_previous));
        snprintf(root_phase, sizeof(root_phase), "%s", phase);
    }
    root_error = error;
    if (total)
        snprintf(root_current, sizeof(root_current), "ROOT: %s error=%d %llu/%llu KiB", phase, error,
                 (unsigned long long)(completed / 1024), (unsigned long long)(total / 1024));
    else
        snprintf(root_current, sizeof(root_current), "ROOT: %s error=%d", phase, error);
    write_serial_fmt_heapless("%s\n", root_current);

    if (!SHOW_BOOT_PROGRESS && !error) return;
    const auto &fbc = root_framebuffer;
    const uint32_t height = SHOW_BOOT_PROGRESS ? reserved_height(fbc) : show_failure(fbc);
    if (!height) return;
    uint32_t top = height + 16;
    uint32_t color = error ? 0x00ff6b6b : 0x00e8edf2;
    const char *lines[] = {root_previous, root_current};
    for (unsigned row = 0; row < 2; ++row)
    {
        uint32_t y = top + row * 18;
        fill(fbc, 0, y, fbc.horizontal_resolution, 18, BACKGROUND);
        for (unsigned column = 0; lines[row][column] && column < fbc.horizontal_resolution / 8; ++column)
        {
            unsigned character = static_cast<unsigned char>(lines[row][column]);
            if (character < 32 || character > 126) character = '?';
            const uint8_t *glyph = &_binary___font_hankaku_bin_start + character * 16;
            for (unsigned gy = 0; gy < 16; ++gy)
                for (unsigned gx = 0; gx < 8; ++gx)
                    if (glyph[gy] & (0x80U >> gx)) fill(fbc, column * 8 + gx, y + gy, 1, 1, color);
        }
    }
    __asm__ volatile("sfence" ::: "memory");
}

void begin(const FrameBufferConfig &fbc, Step step)
{
    update_steps(fbc, step, step, Cell::Entered);
}

void returned(const FrameBufferConfig &fbc, Step step)
{
    update_steps(fbc, step, step, Cell::Returned);
}

void skip(const FrameBufferConfig &fbc, Step first, Step last)
{
    update_steps(fbc, first, last, Cell::Skipped);
}

} // namespace boot_debug
#endif
