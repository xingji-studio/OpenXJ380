// SPDX-License-Identifier: Apache-2.0
// Written against the published Wayland 1.23 and xdg-shell 1.36 protocols.
// This is an independent implementation, not a source port of a compositor.
#include "server.h"
#include "../../include/ime_utf8.h"
#include <stdlib.h>
#include <string.h>

namespace xjwayland
{
namespace
{
constexpr uint32_t object_limit = 4096;
constexpr size_t wire_limit = 65536, fd_limit = 64, pool_limit = 256 * 1024 * 1024;
constexpr uint32_t offer_base = 0xff000000U, offer_limit = 64;
enum Kind { Display, Registry, Callback, Compositor, Shm, PoolObject, BufferObject,
            SurfaceObject, Region, Shell, XdgSurface, Toplevel, Output, Seat, PointerObject, KeyboardObject,
            DataManager, DataSourceObject, DataDevice, DataOffer, DmabufFactory, DmabufParams, Drm,
            RelativeManager,
            RelativePointer,
            ConstraintsManager,
            LockedPointer,
            ConfinedPointer,
            DmabufFeedback,
            Subcompositor,
            Subsurface,
            PositionerObject,
            Popup,
            SinglePixelManager,
            Viewporter,
            ViewportObject,
            DecorationManager,
            ToplevelDecoration,
            TextInputManager,
            TextInputObject,
            PresentationManager,
            PresentationFeedbackObject
};
constexpr const char *interfaces[] = {"wl_display",
                                      "wl_registry",
                                      "wl_callback",
                                      "wl_compositor",
                                      "wl_shm",
                                      "wl_shm_pool",
                                      "wl_buffer",
                                      "wl_surface",
                                      "wl_region",
                                      "xdg_wm_base",
                                      "xdg_surface",
                                      "xdg_toplevel",
                                      "wl_output",
                                      "wl_seat",
                                      "wl_pointer",
                                      "wl_keyboard",
                                      "wl_data_device_manager",
                                      "wl_data_source",
                                      "wl_data_device",
                                      "wl_data_offer",
                                      "zwp_linux_dmabuf_v1",
                                      "zwp_linux_buffer_params_v1",
                                      "wl_drm",
                                      "zwp_relative_pointer_manager_v1",
                                      "zwp_relative_pointer_v1",
                                      "zwp_pointer_constraints_v1",
                                      "zwp_locked_pointer_v1",
                                      "zwp_confined_pointer_v1",
                                      "zwp_linux_dmabuf_feedback_v1",
                                      "wl_subcompositor",
                                      "wl_subsurface",
                                      "xdg_positioner",
                                      "xdg_popup",
                                      "wp_single_pixel_buffer_manager_v1",
                                      "wp_viewporter",
                                      "wp_viewport",
                                      "zxdg_decoration_manager_v1",
                                      "zxdg_toplevel_decoration_v1",
                                      "zwp_text_input_manager_v3",
                                      "zwp_text_input_v3",
                                      "wp_presentation",
                                      "wp_presentation_feedback"};
static_assert(sizeof(interfaces) / sizeof(interfaces[0]) == PresentationFeedbackObject + 1,
              "protocol interface inventory");
constexpr unsigned tree_depth_limit = 64;
struct RectOp
{
    int32_t x, y, width, height;
    bool    add;
};
struct InputRegion
{
    RectOp   rects[64];
    unsigned count;
};
struct Placement
{
    uint32_t surface;
    int32_t  x, y;
};
struct Layout
{
    Placement *items;
    unsigned   count;
};
struct Positioner
{
    int32_t  width, height, x, y, anchor_width, anchor_height, offset_x, offset_y;
    uint32_t anchor, gravity, adjustment;
};
struct TextInput
{
    TextInputState pending;
    uint32_t commits;
    bool changed;
};
struct Constraint
{
    uint32_t lifetime;
    bool active, defunct, limited, pending_limited, region_pending;
    bool     cached_limited, cached_pending;
};
struct DataSource
{
    unsigned references, count;
    uint32_t id;
    char mime[16][128];
};
struct Pool
{
    unsigned references;
    int fd;
    size_t size;
    void *mapping;
};
constexpr uint32_t argb8888 = 0x34325241U, abgr8888 = 0x34324241U;
constexpr uint32_t xrgb8888 = 0x34325258U, xbgr8888 = 0x34324258U;
constexpr uint64_t implicit_modifier = 0x00ffffffffffffffULL;
constexpr uint32_t dmabuf_feedback_version = 4;
struct FormatEntry
{
    uint32_t fourcc, padding;
    uint64_t modifier;
};
static_assert(sizeof(FormatEntry) == 16, "linux-dmabuf format table layout");
constexpr FormatEntry dmabuf_formats[] = {{argb8888, 0, implicit_modifier}, {abgr8888, 0, implicit_modifier},
                                        {xrgb8888, 0, implicit_modifier}, {xbgr8888, 0, implicit_modifier}};
struct Parameters
{
    int fd;
    bool used;
    Dmabuf image;
};
struct Buffer
{
    unsigned references;
    uint32_t id, offset, width, height, stride, format;
    Pool *pool;
    void *image;
    uint8_t  single_pixel[4];
    bool     single;
};
struct ViewportState
{
    int32_t source_x, source_y, source_width, source_height;
    int32_t destination_width, destination_height;
    bool    source_set, destination_set;
};
struct Surface;
struct PresentationGroup
{
    PresentationGroup *next;
    uint64_t ticket;
    unsigned references;
};
struct PresentationFeedback
{
    uint64_t commit;
    PresentationGroup *group;
};
struct Configure
{
    uint32_t serial;
    Decoration decoration;
};
struct CachedChild
{
    uint32_t     id;
    Surface     *state;
    CachedChild *next;
};
struct Surface
{
    uint32_t xdg, role, decoration;
    Decoration preferred_decoration, acknowledged_decoration;
    bool decoration_configured;
    Buffer *pending, *current;
    uint8_t *pixels;
    void *capture;
    size_t pixel_bytes;
    bool attached, configured, acknowledged, entered, maximized, resizing, cursor;
    bool x11, x11_mapped, x11_decorated;
    bool input_limited, pending_input_limited;
    uint32_t configure_width, configure_height;
    uint32_t scale, pending_scale;
    Configure configures[32];
    unsigned configure_count;
    uint32_t callbacks[32];
    unsigned callback_count;
    int32_t x, y, width, height, pending_x, pending_y, pending_width, pending_height;
    char title[256];
    // Pending state is snapshotted at commit, even when an ancestor delays its
    // application. Cached pixels are owned copies, never released SHM aliases.
    Surface     *cached;
    CachedChild *children;
    Layout       layout, pending_layout;
    InputRegion  input, pending_input;
    uint32_t     subsurface, parent;
    uint64_t     feedback_commit;
    uint32_t      viewport_object;
    ViewportState viewport, pending_viewport;
    bool         sub_role, synchronized;
    uint32_t     popup_parent;
    uint64_t     popup_order;
    Positioner   positioner;
    int32_t      popup_x, popup_y, popup_width, popup_height;
    bool         popup_role, toplevel_role, dismissed, grabbed;
};
struct Object
{
    Kind kind;
    uint32_t version, parent, factory;
    uint32_t pointer_enter_serial;
    void *data;
};
struct Global { uint32_t name; const char *interface; uint32_t version; Kind kind; };
constexpr Global globals[] = {
    {1,  "wl_compositor",                     4,                       Compositor        },
    {2,  "wl_shm",                            1,                       Shm               },
    {3,  "xdg_wm_base",                       1,                       Shell             },
    {4,  "wl_output",                         2,                       Output            },
    {5,  "wl_seat",                           5,                       Seat              },
    {6,  "wl_data_device_manager",            1,                       DataManager       },
    {7,  "zwp_linux_dmabuf_v1",               dmabuf_feedback_version, DmabufFactory     },
    {8,  "wl_drm",                            2,                       Drm               },
    {9,  "zwp_relative_pointer_manager_v1",   1,                       RelativeManager   },
    {10, "zwp_pointer_constraints_v1",        1,                       ConstraintsManager},
    // Keep the XSK2.1 global numbers stable for decorations and text input;
    // newly added globals follow them so existing clients can reconnect
    // without depending on a different registry numbering scheme.
    {11, "zxdg_decoration_manager_v1",        1,                       DecorationManager },
    {12, "zwp_text_input_manager_v3",         1,                       TextInputManager  },
    {13, "wl_subcompositor",                  1,                       Subcompositor     },
    {14, "wp_single_pixel_buffer_manager_v1", 1,                       SinglePixelManager},
    {15, "wp_viewporter",                     1,                       Viewporter        },
    {16, "wp_presentation",                   1,                       PresentationManager}
};

class Reader
{
    const uint8_t *bytes;
    size_t length, position = 0;
public:
    bool valid = true;
    Reader(const void *data, size_t size) : bytes(static_cast<const uint8_t *>(data)), length(size) {}
    uint32_t word()
    {
        uint32_t result = 0;
        if (length - position < 4) { valid = false; return 0; }
        memcpy(&result, bytes + position, 4);
        position += 4;
        return result;
    }
    const char *string(bool nullable = false)
    {
        size_t size = word();
        if (valid && !size && nullable) return nullptr;
        if (!valid || !size || size > length - position) { valid = false; return ""; }
        const char *result = reinterpret_cast<const char *>(bytes + position);
        size_t padded = (size + 3) & ~size_t(3);
        if (padded > length - position || result[size - 1] || memchr(result, 0, size - 1))
        { valid = false; return ""; }
        position += padded;
        return result;
    }
    bool done() const { return valid && position == length; }
};

class Event
{
    uint32_t bytes[512] = {};
    size_t size = 8;
public:
    Event(uint32_t object, unsigned opcode) { bytes[0] = object; bytes[1] = opcode; }
    Event &word(uint32_t value) { memcpy(reinterpret_cast<uint8_t *>(bytes) + size, &value, 4); size += 4; return *this; }
    Event &string(const char *value)
    {
        if (!value) return word(0);
        size_t count = strlen(value) + 1;
        word(uint32_t(count));
        memcpy(reinterpret_cast<uint8_t *>(bytes) + size, value, count);
        size += (count + 3) & ~size_t(3);
        return *this;
    }
    Event &array(const void *value, size_t count)
    {
        word(uint32_t(count));
        if (count) memcpy(reinterpret_cast<uint8_t *>(bytes) + size, value, count);
        size += (count + 3) & ~size_t(3);
        return *this;
    }
    bool send(const Backend &backend)
    {
        bytes[1] |= uint32_t(size) << 16;
        return backend.emit(backend.context, bytes, size);
    }
    bool send_fd(const Backend &backend, int fd)
    {
        bytes[1] |= uint32_t(size) << 16;
        return backend.emit_fd && backend.emit_fd(backend.context, bytes, size, fd);
    }
};
} // namespace

struct Session
{
    Backend backend;
    Object *objects[object_limit];
    Object *offers[offer_limit];
    DataSource *selection;
    uint8_t wire[wire_limit];
    size_t length;
    int descriptors[fd_limit];
    size_t descriptor_count;
    size_t mapped_bytes;
    size_t imported_bytes;
    size_t retained_bytes;
    unsigned    cached_count;
    uint32_t serial;
    uint32_t keyboard_surface, pointer_surface;
    uint32_t pointer_press_surface, pointer_press_serial;
    uint32_t modifiers_depressed, modifiers_latched, modifiers_locked, modifiers_group;
    bool failed;
    const char *error;
    RequestInfo request;
    char render_node[128];
    uint64_t dmabuf_device;
    int (*create_dmabuf_table)(void *, const void *, size_t);
    bool relative_pointer_enabled, server_decorations;
    PointerLockBackend pointer_lock;
    uint32_t active_lock;
    int32_t pointer_x, pointer_y;
    TextInputBackend text_input;
    uint32_t active_text_input, text_control;
    bool text_password;
    uint64_t           popup_order;
    uint32_t           keyboard_press_serial;
    uint32_t           pointer_buttons, pointer_grab_surface;
    PresentationBackend presentation;
    PresentationGroup *presentation_groups;
    uint64_t next_commit;
    unsigned feedback_count;
    bool destroying;

    bool finish_feedback(uint32_t id, const PresentationTime *time)
    {
        Object *object = lookup(id, PresentationFeedbackObject);
        if (!object) return true;
        auto *feedback = static_cast<PresentationFeedback *>(object->data);
        if (!feedback) return true; // Allocation failure is cleaned up by destroy().
        bool success = true;
        if (!destroying)
        {
            if (time)
            {
                for (uint32_t output = 2; success && output < object_limit; ++output)
                    if (lookup(output, Output)) success = Event(id, 0).word(output).send(backend);
                const uint64_t seconds = time->nanoseconds / 1000000000ULL;
                success = success && Event(id, 1).word(uint32_t(seconds >> 32)).word(uint32_t(seconds))
                    .word(uint32_t(time->nanoseconds % 1000000000ULL)).word(time->refresh)
                    .word(uint32_t(time->sequence >> 32)).word(uint32_t(time->sequence)).word(time->flags).send(backend);
            }
            else success = Event(id, 2).send(backend);
        }
        if (feedback->group) --feedback->group->references;
        free(feedback);
        --feedback_count;
        if (destroying)
        {
            free(objects[id]);
            objects[id] = nullptr;
        }
        else success = deleted(id) && success;
        return success;
    }

    bool discard_feedback(uint64_t commit, uint32_t surface = 0)
    {
        if (!feedback_count || (!commit && !surface)) return true;
        bool success = true;
        for (uint32_t id = 2; id < object_limit; ++id)
        {
            Object *object = lookup(id, PresentationFeedbackObject);
            if (!object) continue;
            auto *feedback = static_cast<PresentationFeedback *>(object->data);
            // A submitted snapshot can still be displayed after a newer
            // surface commit. Only its backend can decide its terminal result.
            if ((surface && object->parent == surface) ||
                (commit && feedback->commit == commit && !feedback->group))
                success = finish_feedback(id, nullptr) && success;
        }
        return success;
    }

    bool poll_feedback()
    {
        PresentationGroup **link = &presentation_groups;
        while (*link)
        {
            PresentationGroup *group = *link;
            PresentationTime time{};
            int status = group->references ? presentation.poll(backend.context, group->ticket, &time) : 0;
            if (status < 0) return reject(1, 2, "native presentation observation failed");
            if (status && status != 1 && status != 2) return reject(1, 2, "invalid presentation result");
            if (status == 1 && (time.flags & ~15U)) return reject(1, 2, "invalid presentation flags");
            if (group->references && !status)
            {
                link = &group->next;
                continue;
            }
            if (!status) presentation.cancel(backend.context, group->ticket);
            group->ticket = 0;
            bool success = true;
            for (uint32_t id = 2; id < object_limit; ++id)
            {
                Object *object = lookup(id, PresentationFeedbackObject);
                if (object && static_cast<PresentationFeedback *>(object->data)->group == group)
                    success = finish_feedback(id, status == 1 ? &time : nullptr) && success;
            }
            *link = group->next;
            free(group);
            if (!success) return false;
        }
        return true;
    }

    void deactivate_text_input()
    {
        if (!active_text_input) return;
        active_text_input = 0;
        text_password = false;
        text_input.update(backend.context, keyboard_surface, {});
    }

    bool reject(uint32_t object, uint32_t code, const char *message)
    {
        if (failed) return false;
        deactivate_text_input();
        if (text_input.update) memset(wire, 0, length);
        if (active_lock) unlock_constraint(active_lock, this->object(active_lock), false);
        Event(1, 0).word(object).word(code).string(message).send(backend);
        failed = true;
        error = message;
        return false;
    }
    Object *object(uint32_t id)
    {
        if (id && id < object_limit) return objects[id];
        if (id >= offer_base && id - offer_base < offer_limit) return offers[id - offer_base];
        return nullptr;
    }
    Object *lookup(uint32_t id, Kind kind)
    {
        Object *found = object(id);
        return found && found->kind == kind ? found : nullptr;
    }
    Object *add(uint32_t id, Kind kind, uint32_t version = 1, uint32_t parent = 0)
    {
        if (id < 2 || id >= object_limit || objects[id])
        { reject(id, 0, "invalid or reused object id"); return nullptr; }
        auto *object = static_cast<Object *>(calloc(1, sizeof(Object)));
        if (!object) { reject(id, 2, "object allocation failed"); return nullptr; }
        object->kind = kind;
        object->version = version;
        object->parent = parent;
        objects[id] = object;
        return object;
    }
    bool deleted(uint32_t id)
    {
        if (id >= offer_base)
        {
            free(offers[id - offer_base]);
            offers[id - offer_base] = nullptr;
            return true; // Server-created IDs do not use wl_display.delete_id.
        }
        free(objects[id]);
        objects[id] = nullptr;
        return Event(1, 1).word(id).send(backend);
    }
    void release(DataSource *source)
    {
        if (source && !--source->references) free(source);
    }
    bool selection_to_device(uint32_t device)
    {
        if (!selection || !selection->id) return Event(device, 5).word(0).send(backend);
        unsigned slot = 0;
        while (slot < offer_limit && offers[slot]) ++slot;
        if (slot == offer_limit) return reject(device, 2, "selection offer limit");
        auto *offer = static_cast<Object *>(calloc(1, sizeof(Object)));
        if (!offer) return reject(device, 2, "selection offer allocation failed");
        uint32_t id = offer_base + slot;
        offer->kind = DataOffer;
        offer->version = 1;
        offer->data = selection;
        ++selection->references;
        offers[slot] = offer;
        if (!Event(device, 0).word(id).send(backend)) return false;
        for (unsigned index = 0; index < selection->count; ++index)
            if (!Event(id, 0).string(selection->mime[index]).send(backend)) return false;
        return Event(device, 5).word(id).send(backend);
    }
    bool publish_selection()
    {
        if (!keyboard_surface) return true;
        for (uint32_t id = 2; id < object_limit; ++id)
            if (lookup(id, DataDevice) && !selection_to_device(id)) return false;
        return true;
    }
    void release(Pool *pool)
    {
        if (pool && !--pool->references)
        {
            backend.unmap(backend.context, pool->mapping, pool->size);
            backend.close_fd(backend.context, pool->fd);
            mapped_bytes -= pool->size;
            free(pool);
        }
    }
    void release(Buffer *buffer)
    {
        if (buffer && !--buffer->references)
        {
            if (buffer->image)
            {
                backend.dmabuf->destroy(backend.context, buffer->image);
                imported_bytes -= size_t(buffer->width) * buffer->height * 4;
            }
            release(buffer->pool);
            free(buffer);
        }
    }
    void clear_pixels(Surface *state)
    {
        retained_bytes -= state->pixel_bytes;
        if (state->capture) backend.dmabuf->release_capture(backend.context, state->capture);
        state->capture = nullptr;
        free(state->pixels);
        state->pixels = nullptr;
        state->pixel_bytes = 0;
    }
    bool copy_pixels(uint32_t id, Surface *state, const Buffer *buffer)
    {
        size_t row_bytes = size_t(buffer->width) * 4;
        size_t bytes = row_bytes * buffer->height; // Buffer dimensions were bounded at creation.
        if (bytes > pool_limit - (retained_bytes - state->pixel_bytes))
            return reject(id, 2, "retained pixel limit");
        if (buffer->image && backend.dmabuf->capture && backend.dmabuf->release_capture)
        {
            void *capture = backend.dmabuf->capture(backend.context, buffer->image);
            if (capture)
            {
                clear_pixels(state);
                state->capture = capture;
                state->pixel_bytes = bytes;
                retained_bytes += bytes;
                return true;
            }
        }
        if (state->capture || state->pixel_bytes != bytes)
        {
            clear_pixels(state);
            state->pixels = static_cast<uint8_t *>(malloc(bytes));
            if (!state->pixels) return reject(id, 2, "retained pixel allocation failed");
            state->pixel_bytes = bytes;
            retained_bytes += bytes;
        }
        if (buffer->image)
            return backend.dmabuf->snapshot(backend.context, buffer->image, state->pixels) ||
                   reject(id, 2, "GPU snapshot failed");
        if (buffer->single)
        {
            memcpy(state->pixels, buffer->single_pixel, sizeof(buffer->single_pixel));
            return true;
        }
        const auto *source = static_cast<const uint8_t *>(buffer->pool->mapping) + buffer->offset;
        if (buffer->stride == row_bytes)
            memcpy(state->pixels, source, bytes);
        else
            for (uint32_t row = 0; row < buffer->height; ++row)
                memcpy(state->pixels + size_t(row) * row_bytes, source + size_t(row) * buffer->stride, row_bytes);
        return true;
    }
    Surface *surface(uint32_t id)
    {
        Object *object = lookup(id, SurfaceObject);
        return object ? static_cast<Surface *>(object->data) : nullptr;
    }
    uint32_t surface_width(const Surface *state) const
    {
        if (!state || !state->current) return 0;
        if (state->viewport.destination_set) return uint32_t(state->viewport.destination_width);
        if (state->viewport.source_set) return uint32_t(state->viewport.source_width / 256);
        return state->current->width / state->scale;
    }
    uint32_t surface_height(const Surface *state) const
    {
        if (!state || !state->current) return 0;
        if (state->viewport.destination_set) return uint32_t(state->viewport.destination_height);
        if (state->viewport.source_set) return uint32_t(state->viewport.source_height / 256);
        return state->current->height / state->scale;
    }
    bool validate_viewport(uint32_t id, const ViewportState &viewport, const Buffer *buffer, uint32_t scale)
    {
        if (!viewport.source_set) return true;
        if (!viewport.destination_set && ((viewport.source_width & 255) || (viewport.source_height & 255)))
            return reject(id, 1, "viewport source size must be integral without destination");
        if (!buffer) return true;
        uint64_t right  = uint64_t(uint32_t(viewport.source_x)) + uint32_t(viewport.source_width);
        uint64_t bottom = uint64_t(uint32_t(viewport.source_y)) + uint32_t(viewport.source_height);
        return (right <= uint64_t(buffer->width / scale) * 256 && bottom <= uint64_t(buffer->height / scale) * 256) ||
               reject(id, 2, "viewport source extends outside buffer");
    }
    uint32_t source_pixel(const Surface *state, uint32_t position, bool horizontal) const
    {
        const Buffer  *buffer        = state->current;
        const uint32_t destination   = horizontal ? surface_width(state) : surface_height(state);
        const uint32_t source_limit  = horizontal ? buffer->width : buffer->height;
        const int32_t  source_origin = horizontal ? state->viewport.source_x : state->viewport.source_y;
        const int32_t  source_extent = horizontal ? state->viewport.source_width : state->viewport.source_height;
        const bool     cropped       = state->viewport.source_set;
        const uint64_t extent        = cropped ? uint32_t(source_extent) : uint64_t(source_limit / state->scale) * 256;
        const uint64_t origin        = cropped ? uint32_t(source_origin) : 0;
        // Use bounded integer nearest-neighbor sampling. Mapping from the
        // retained immutable buffer avoids rereading released SHM/GPU data on
        // viewport-only commits, including synchronized subsurface updates.
        const uint64_t logical = origin + (destination ? uint64_t(position) * extent / destination : 0);
        const uint64_t pixel   = logical * state->scale / 256;
        return uint32_t(pixel < source_limit ? pixel : source_limit - 1);
    }
    bool copy_layout(Layout &destination, const Layout &source)
    {
        auto *items = static_cast<Placement *>(malloc(source.count * sizeof(Placement)));
        if (!items) return reject(1, 2, "surface layout allocation failed");
        memcpy(items, source.items, source.count * sizeof(Placement));
        free(destination.items);
        destination = {items, source.count};
        return true;
    }
    void remove_child(Layout &layout, uint32_t child)
    {
        for (unsigned i = 0; i < layout.count; ++i)
            if (layout.items[i].surface == child)
            {
                memmove(layout.items + i, layout.items + i + 1, (--layout.count - i) * sizeof(Placement));
                return;
            }
    }
    bool insert_child(Layout &layout, uint32_t child)
    {
        if (layout.count >= object_limit) return reject(child, 2, "surface layout limit");
        auto *items = static_cast<Placement *>(realloc(layout.items, (layout.count + 1) * sizeof(Placement)));
        if (!items) return reject(child, 2, "surface layout allocation failed");
        layout.items                 = items;
        layout.items[layout.count++] = {child, 0, 0};
        return true;
    }
    void discard_cache(Surface *state)
    {
        if (!state->cached) return;
        free_snapshot(state->cached);
        state->cached = nullptr;
    }
    void free_snapshot(Surface *snapshot)
    {
        if (!discard_feedback(snapshot->feedback_commit))
            reject(1, 2, "presentation feedback output failed");
        while (snapshot->children)
        {
            CachedChild *child = snapshot->children;
            snapshot->children = child->next;
            free_snapshot(child->state);
            free(child);
        }
        clear_pixels(snapshot);
        release(snapshot->current);
        free(snapshot->layout.items);
        free(snapshot);
        --cached_count;
    }
    bool merge_snapshot(Surface *older, Surface *newer)
    {
        if (older->callback_count + newer->callback_count > 32) return reject(1, 2, "cached callback limit");
        if (!discard_feedback(older->feedback_commit)) return false;
        older->feedback_commit = newer->feedback_commit;
        newer->feedback_commit = 0;
        if (newer->attached)
        {
            release(older->current);
            clear_pixels(older);
            older->current     = newer->current;
            newer->current     = nullptr;
            older->pixels      = newer->pixels;
            newer->pixels      = nullptr;
            older->capture     = newer->capture;
            newer->capture     = nullptr;
            older->pixel_bytes = newer->pixel_bytes;
            newer->pixel_bytes = 0;
            older->attached    = true;
        }
        older->scale         = newer->scale;
        older->viewport      = newer->viewport;
        older->x             = newer->x;
        older->y             = newer->y;
        older->width         = newer->width;
        older->height        = newer->height;
        older->input         = newer->input;
        older->input_limited = newer->input_limited;
        free(older->layout.items);
        older->layout = newer->layout;
        newer->layout = {};
        memcpy(older->callbacks + older->callback_count, newer->callbacks, newer->callback_count * sizeof(uint32_t));
        older->callback_count += newer->callback_count;
        while (newer->children)
        {
            CachedChild *child    = newer->children;
            CachedChild *previous = older->children;
            while (previous && previous->id != child->id)
                previous = previous->next;
            if (previous)
            {
                if (!merge_snapshot(previous->state, child->state)) return false;
                newer->children = child->next;
                free(child);
            }
            else
            {
                newer->children = child->next;
                child->next     = older->children;
                older->children = child;
            }
        }
        free_snapshot(newer);
        return true;
    }
    bool capture_children(uint32_t id, Surface *snapshot)
    {
        bool inherited = effectively_synchronized(id);
        for (uint32_t child = 2; child < object_limit; ++child)
        {
            Surface *sub = surface(child);
            if (!sub || !sub->subsurface || sub->parent != id || !sub->cached || (!inherited && !sub->synchronized))
                continue;
            CachedChild *previous = snapshot->children;
            while (previous && previous->id != child)
                previous = previous->next;
            if (previous)
            {
                if (!merge_snapshot(previous->state, sub->cached)) return false;
                sub->cached = nullptr;
            }
            else
            {
                auto *link = static_cast<CachedChild *>(calloc(1, sizeof(CachedChild)));
                if (!link) return reject(id, 2, "cached child allocation failed");
                *link              = {child, sub->cached, snapshot->children};
                snapshot->children = link;
                sub->cached        = nullptr;
            }
        }
        return true;
    }
    uint32_t root(uint32_t id)
    {
        for (unsigned depth = 0; id && depth < tree_depth_limit; ++depth)
        {
            Surface *state = surface(id);
            if (!state) return 0;
            uint32_t parent = state->sub_role ? state->parent : state->popup_parent;
            if (!parent) return state->sub_role || state->popup_role ? 0 : id;
            id = parent;
        }
        return 0;
    }
    bool effectively_synchronized(uint32_t id)
    {
        for (unsigned depth = 0; id && depth < tree_depth_limit; ++depth)
        {
            Surface *state = surface(id);
            if (!state || !state->subsurface) return false;
            if (state->synchronized) return true;
            id = state->parent;
        }
        return false;
    }
    bool descendant(uint32_t child, uint32_t ancestor)
    {
        for (unsigned depth = 0; child && depth < tree_depth_limit; ++depth)
        {
            if (child == ancestor) return true;
            Surface *state = surface(child);
            child          = state ? state->sub_role ? state->parent : state->popup_parent : 0;
        }
        return false;
    }
    unsigned branch_height(uint32_t id, unsigned depth = 0)
    {
        if (depth >= tree_depth_limit) return tree_depth_limit;
        unsigned height = 1;
        for (uint32_t child = 2; child < object_limit; ++child)
        {
            Surface *state = surface(child);
            if (!state || (state->parent != id && state->popup_parent != id)) continue;
            unsigned next = 1 + branch_height(child, depth + 1);
            if (next > height) height = next;
        }
        return height;
    }
    bool surface_offset(uint32_t child, uint32_t ancestor, int64_t &x, int64_t &y)
    {
        x = y = 0;
        for (unsigned depth = 0; child && depth < tree_depth_limit; ++depth)
        {
            if (child == ancestor) return true;
            Surface *state = surface(child);
            if (!state) return false;
            uint32_t parent_id = state->sub_role ? state->parent : state->popup_parent;
            Surface *parent    = surface(parent_id);
            if (!parent) return false;
            if (state->sub_role)
            {
                bool found = false;
                for (unsigned i = 0; i < parent->layout.count; ++i)
                    if (parent->layout.items[i].surface == child)
                    {
                        x     += parent->layout.items[i].x;
                        y     += parent->layout.items[i].y;
                        found  = true;
                        break;
                    }
                if (!found) return false;
            }
            else
            {
                x += int64_t(parent->x) + state->popup_x - state->x;
                y += int64_t(parent->y) + state->popup_y - state->y;
            }
            child = parent_id;
        }
        return false;
    }
    uint32_t top_grab(uint32_t target)
    {
        uint32_t result = 0;
        uint64_t order  = 0;
        for (uint32_t id = 2; id < object_limit; ++id)
        {
            Surface *state = surface(id);
            if (state && state->grabbed && !state->dismissed && state->role && state->current &&
                (!target || root(id) == target) && state->popup_order > order)
            {
                result = id;
                order  = state->popup_order;
            }
        }
        return result;
    }
    bool release_desynchronized(Surface *snapshot)
    {
        CachedChild **cursor = &snapshot->children;
        while (*cursor)
        {
            CachedChild *child = *cursor;
            if (!effectively_synchronized(child->id))
            {
                *cursor      = child->next;
                bool applied = apply_snapshot(child->id, child->state);
                free(child);
                if (!applied) return false;
            }
            else
            {
                if (!release_desynchronized(child->state)) return false;
                cursor = &child->next;
            }
        }
        return true;
    }
    bool forget_snapshot_child(Surface *snapshot, uint32_t target)
    {
        remove_child(snapshot->layout, target);
        CachedChild **cursor = &snapshot->children;
        while (*cursor)
        {
            CachedChild *child = *cursor;
            if (child->id == target)
            {
                if (!discard_snapshot_callbacks(child->state)) return false;
                *cursor = child->next;
                free_snapshot(child->state);
                free(child);
            }
            else
            {
                if (!forget_snapshot_child(child->state, target)) return false;
                cursor = &child->next;
            }
        }
        return true;
    }
    bool input_contains(Surface *state, int64_t x, int64_t y)
    {
        if (!state->input_limited) return true;
        bool inside = false;
        for (unsigned i = 0; i < state->input.count; ++i)
        {
            const RectOp &rect = state->input.rects[i];
            if (x >= int64_t(rect.x) * 256 && y >= int64_t(rect.y) * 256 && x < (int64_t(rect.x) + rect.width) * 256 &&
                y < (int64_t(rect.y) + rect.height) * 256)
                inside = rect.add;
        }
        return inside;
    }
    uint32_t hit_test(uint32_t id, int64_t &x, int64_t &y, unsigned depth = 0)
    {
        Surface *state = surface(id);
        if (!state || !state->current || state->dismissed || depth >= tree_depth_limit) return 0;
        uint64_t order = ~uint64_t(0);
        for (;;)
        {
            uint32_t target   = 0;
            uint64_t selected = 0;
            for (uint32_t child = 2; child < object_limit; ++child)
            {
                Surface *popup = surface(child);
                if (popup && popup->popup_parent == id && popup->role && !popup->dismissed &&
                    popup->popup_order < order && popup->popup_order > selected)
                {
                    selected = popup->popup_order;
                    target   = child;
                }
            }
            if (!target) break;
            Surface *popup   = surface(target);
            int64_t  local_x = x - int64_t(state->x + int64_t(popup->popup_x) - popup->x) * 256;
            int64_t  local_y = y - int64_t(state->y + int64_t(popup->popup_y) - popup->y) * 256;
            uint32_t hit     = hit_test(target, local_x, local_y, depth + 1);
            if (hit)
            {
                x = local_x;
                y = local_y;
                return hit;
            }
            order = selected;
        }
        for (unsigned i = state->layout.count; i-- > 0;)
        {
            const Placement &item = state->layout.items[i];
            if (item.surface == id)
            {
                if (x >= 0 && y >= 0 && x < int64_t(surface_width(state)) * 256 &&
                    y < int64_t(surface_height(state)) * 256 && input_contains(state, x, y))
                    return id;
                continue;
            }
            int64_t  local_x = x - int64_t(item.x) * 256, local_y = y - int64_t(item.y) * 256;
            uint32_t hit = hit_test(item.surface, local_x, local_y, depth + 1);
            if (hit)
            {
                x = local_x;
                y = local_y;
                return hit;
            }
        }
        return 0;
    }
    bool dmabuf_available() const
    {
        return backend.dmabuf && backend.dmabuf->import && backend.dmabuf->snapshot && backend.dmabuf->destroy;
    }
    uint32_t global_version(const Global &global) const
    {
        return global.kind == DmabufFactory && !create_dmabuf_table ? dmabuf_feedback_version - 1 : global.version;
    }
    bool send_dmabuf_feedback(uint32_t id)
    {
        int fd = create_dmabuf_table(backend.context, dmabuf_formats, sizeof(dmabuf_formats));
        if (fd < 0) return reject(1, 2, "GPU format table allocation failed");
        bool sent = Event(id, 1).word(sizeof(dmabuf_formats)).send_fd(backend, fd);
        backend.close_fd(backend.context, fd);
        // All surfaces in this session use the same sampling device and formats.
        uint16_t formats[sizeof(dmabuf_formats) / sizeof(dmabuf_formats[0])];
        for (unsigned index = 0; index < sizeof(formats) / sizeof(formats[0]); ++index)
            formats[index] = uint16_t(index);
        return sent && Event(id, 2).array(&dmabuf_device, sizeof(dmabuf_device)).send(backend) &&
               Event(id, 4).array(&dmabuf_device, sizeof(dmabuf_device)).send(backend) &&
               Event(id, 6).word(0).send(backend) &&
               Event(id, 5).array(formats, sizeof(formats)).send(backend) &&
               Event(id, 3).send(backend) && Event(id, 0).send(backend);
    }
    void release_parameters(Parameters *params)
    {
        if (!params) return;
        if (params->fd >= 0) backend.close_fd(backend.context, params->fd);
        free(params);
    }
    bool create_dmabuf(uint32_t id, Parameters *params, uint32_t child, bool immediate)
    {
        params->used = true;
        const auto &d = params->image;
        if (params->fd < 0) return reject(id, 3, "missing plane");
        if (!d.width || !d.height || d.width > 8192 || d.height > 8192)
            return reject(id, 5, "invalid image dimensions");
        if ((d.format != argb8888 && d.format != abgr8888 && d.format != xrgb8888 && d.format != xbgr8888) ||
            d.modifier != implicit_modifier || (d.flags & ~1U))
            return reject(id, 4, "unsupported image format, modifier or flags");
        size_t bytes = size_t(d.width) * d.height * 4;
        if (d.offset || d.stride != d.width * 4) return reject(id, 6, "unsupported image layout");
        void *image = bytes <= pool_limit - imported_bytes ? backend.dmabuf->import(backend.context, params->fd, d) : nullptr;
        backend.close_fd(backend.context, params->fd);
        params->fd = -1;
        if (!image) return immediate ? reject(id, 7, "GPU import failed") : Event(id, 1).send(backend);
        Object *created = nullptr;
        if (immediate) created = add(child, BufferObject);
        else
        {
            unsigned slot = 0;
            while (slot < offer_limit && offers[slot]) ++slot;
            if (slot < offer_limit)
            {
                child = offer_base + slot;
                created = static_cast<Object *>(calloc(1, sizeof(Object)));
                if (created) { created->kind = BufferObject; created->version = 1; offers[slot] = created; }
            }
        }
        auto *buffer = created ? static_cast<Buffer *>(calloc(1, sizeof(Buffer))) : nullptr;
        if (!buffer)
        {
            backend.dmabuf->destroy(backend.context, image);
            return reject(id, 7, "GPU buffer allocation failed");
        }
        *buffer = {
            1,       child, 0,  d.width, d.height, d.width * 4, uint32_t(d.format == xrgb8888 || d.format == xbgr8888),
            nullptr, image, {}, false};
        imported_bytes += bytes;
        created->data = buffer;
        return immediate || Event(id, 0).word(child).send(backend);
    }
    bool seat_available() const
    {
        return backend.emit_fd && backend.seat_ready && backend.seat_ready(backend.context) &&
               backend.keymap_fd >= 0 && backend.keymap_size > 1 && backend.keymap_size <= 1024 * 1024;
    }
    uint32_t next_serial()
    {
        if (++serial == 0) ++serial;
        return serial;
    }
    bool unlock_constraint(uint32_t id, Object *object, bool notify)
    {
        auto *constraint = static_cast<Constraint *>(object->data);
        if (!constraint || !constraint->active) return true;
        // Release native capture before queuing notifications, including when
        // the client transport has already failed. Never strand the cursor.
        pointer_lock.unlock(backend.context, object->parent);
        constraint->active = false;
        if (active_lock == id) active_lock = 0;
        if (constraint->lifetime == 1) constraint->defunct = true;
        return !notify || Event(id, 1).send(backend);
    }
    bool lock_eligible(const Object *object)
    {
        auto *constraint = static_cast<Constraint *>(object->data);
        Surface *state = surface(object->parent);
        return seat_available() && !constraint->defunct && !constraint->limited && state && !state->input_limited &&
               state->current && (state->role || (state->x11 && state->x11_mapped)) &&
               object->parent == pointer_surface && object->parent == keyboard_surface && pointer_x >= 0 &&
               pointer_y >= 0 && int64_t(pointer_x) < int64_t(surface_width(state)) * 256 &&
               int64_t(pointer_y) < int64_t(surface_height(state)) * 256;
    }
    bool update_constraints()
    {
        if (!pointer_lock.lock) return true;
        if (active_lock)
        {
            Object *object = lookup(active_lock, LockedPointer);
            if (object && lock_eligible(object)) return true;
            if (object && !unlock_constraint(active_lock, object, true)) return false;
        }
        for (uint32_t id = 2; id < object_limit; ++id)
        {
            Object *object = lookup(id, LockedPointer);
            if (!object || !lock_eligible(object)) continue;
            if (!pointer_lock.lock(backend.context, object->parent)) return true;
            auto *constraint = static_cast<Constraint *>(object->data);
            constraint->active = true;
            active_lock = id;
            if (Event(id, 0).send(backend)) return true;
            unlock_constraint(id, object, false);
            return false;
        }
        return true;
    }
    bool retire_constraints(uint32_t surface_id)
    {
        if (!pointer_lock.lock) return true;
        for (uint32_t id = 2; id < object_limit; ++id)
        {
            Object *object = this->object(id);
            if (!object || (object->kind != LockedPointer && object->kind != ConfinedPointer) ||
                object->parent != surface_id) continue;
            bool sent = unlock_constraint(id, object, true);
            static_cast<Constraint *>(object->data)->defunct = true;
            object->parent = 0; // A recycled surface ID cannot inherit this request.
            if (!sent) return false;
        }
        return true;
    }
    bool text_focus(uint32_t target, bool enter)
    {
        if (!text_input.update) return true;
        if (!enter) deactivate_text_input();
        for (uint32_t id = 2; id < object_limit; ++id)
        {
            Object *object = lookup(id, TextInputObject);
            if (!object) continue;
            auto *input = static_cast<TextInput *>(object->data);
            // State belongs to the focused editor. The commit counter belongs
            // to the object and survives leave/enter and repeated enables.
            input->pending = {};
            input->changed = false;
            if (!Event(id, enter ? 0 : 1).word(target).send(backend)) return false;
        }
        return true;
    }
    void commit_input_state(uint32_t id, TextInput *input)
    {
        ++input->commits;
        if (!keyboard_surface || !input->changed) return;
        input->changed = false;
        TextInputState &pending = input->pending;
        if (active_text_input && active_text_input != id)
        {
            // A seat may have multiple text-input objects but only one
            // enabled editor. A conflicting enable must not take over later.
            pending = {};
            return;
        }
        if (!pending.enabled)
        {
            deactivate_text_input();
            return;
        }
        if (!pending.control)
        {
            if (++text_control == 0) ++text_control;
            pending.control = text_control;
        }
        active_text_input = id;
        text_password = pending.password;
        text_input.update(backend.context, keyboard_surface, pending);
    }
    bool keyboard_focus(uint32_t target, bool notify_activation = true)
    {
        if (target && !surface(target)) return false;
        if (keyboard_surface == target) return true;
        if (active_lock && !unlock_constraint(active_lock, object(active_lock), true)) return false;
        uint32_t previous = keyboard_surface;
        bool had_focus = previous != 0;
        if (previous && !text_focus(previous, false)) return false;
        if (keyboard_surface)
            for (uint32_t id = 2; id < object_limit; ++id)
                if (lookup(id, KeyboardObject) && !Event(id, 2).word(next_serial()).word(keyboard_surface).send(backend))
                    return false;
        keyboard_surface = target;
        keyboard_press_serial = 0;
        // Native window activation is our desktop policy for CSD styling.
        // Keyboard enter/leave alone does not update xdg_toplevel state.
        // Teardown withdraws focus without configuring an unmapped role.
        if (notify_activation)
        {
            uint32_t transition[] = {previous, target};
            for (uint32_t id : transition)
            {
                Surface *state = id ? surface(id) : nullptr;
                if (state && !state->popup_role && state->configured && state->current && !configure(id, state))
                    return false;
            }
        }
        if (!target) return update_constraints();
        if (!had_focus && !publish_selection()) return false;
        for (uint32_t id = 2; id < object_limit; ++id)
            if (lookup(id, KeyboardObject) &&
                (!Event(id, 1).word(next_serial()).word(target).array(nullptr, 0).send(backend) ||
                 !Event(id, 4).word(next_serial()).word(modifiers_depressed).word(modifiers_latched)
                     .word(modifiers_locked).word(modifiers_group).send(backend))) return false;
        return text_focus(target, true) && update_constraints();
    }
    bool pointer_focus(uint32_t target, int32_t x, int32_t y, uint32_t time)
    {
        if (target && !surface(target)) return false;
        if (!target) pointer_buttons = pointer_grab_surface = 0;
        bool changed = pointer_surface != target;
        if (pointer_surface != target)
        {
            // A native capture cancellation can leave while a button is still
            // held. Focus return must require a fresh press for move/resize.
            pointer_press_surface = pointer_press_serial = 0;
            if (active_lock && !unlock_constraint(active_lock, object(active_lock), true)) return false;
            if (pointer_surface)
                for (uint32_t id = 2; id < object_limit; ++id)
                {
                    Object *pointer = lookup(id, PointerObject);
                    if (!pointer) continue;
                    if (!Event(id, 1).word(next_serial()).word(pointer_surface).send(backend)) return false;
                    // A compositor grab can withdraw focus without an enter
                    // or motion afterwards. Complete that leave's logical
                    // group now so clients do not wait for a later frame.
                    if (!target && pointer->version >= 5 && !Event(id, 5).send(backend)) return false;
                }
            pointer_surface = target;
            if (target)
                for (uint32_t id = 2; id < object_limit; ++id)
                {
                    Object *pointer = lookup(id, PointerObject);
                    if (!pointer) continue;
                    pointer->pointer_enter_serial = next_serial();
                    if (!Event(id, 0).word(pointer->pointer_enter_serial).word(target)
                            .word(uint32_t(x)).word(uint32_t(y)).send(backend))
                        return false;
                }
        }
        if (!active_lock) { pointer_x = x; pointer_y = y; }
        if (!update_constraints()) return false;
        if (active_lock)
        {
            // An enter is still a complete wl_pointer group, even when the
            // newly activated lock suppresses its following absolute motion.
            if (changed)
                for (uint32_t id = 2; id < object_limit; ++id)
                {
                    Object *pointer = lookup(id, PointerObject);
                    if (pointer && pointer->version >= 5 && !Event(id, 5).send(backend)) return false;
                }
            return true; // Relative motion/buttons/axis remain independent.
        }
        if (target)
            for (uint32_t id = 2; id < object_limit; ++id)
            {
                Object *pointer = lookup(id, PointerObject);
                if (!pointer) continue;
                if (!Event(id, 2).word(time).word(uint32_t(x)).word(uint32_t(y)).send(backend)) return false;
                if (pointer->version >= 5 && !Event(id, 5).send(backend)) return false;
            }
        return true;
    }
    bool clear_focus(uint32_t target)
    {
        if (descendant(pointer_press_surface, target)) pointer_press_surface = pointer_press_serial = 0;
        if (descendant(keyboard_surface, target) && !keyboard_focus(0, false)) return false;
        if (descendant(pointer_surface, target) && !pointer_focus(0, 0, 0, backend.milliseconds(backend.context)))
            return false;
        return true;
    }
    bool configure(uint32_t id, Surface *state, uint32_t width = 0, uint32_t height = 0)
    {
        if (!state->xdg || !state->role) return true;
        if (state->configure_count == 32) return reject(state->xdg, 2, "too many unacknowledged configures");
        // A focus-only configure retains the native size of a maximized or
        // resizing window; zero dimensions must not overwrite that geometry.
        if (width || height)
        {
            state->configure_width = width;
            state->configure_height = height;
        }
        else
        {
            width = state->configure_width;
            height = state->configure_height;
        }
        if (state->popup_role)
        {
            if (state->dismissed) return true;
            if (!Event(state->role, 0)
                     .word(uint32_t(state->popup_x))
                     .word(uint32_t(state->popup_y))
                     .word(uint32_t(state->popup_width))
                     .word(uint32_t(state->popup_height))
                     .send(backend))
                return false;
        }
        else
        {
            uint32_t states[3] = {};
            unsigned count     = 0;
            if (keyboard_surface == id) states[count++] = 4;
            if (state->maximized) states[count++] = 1;
            if (state->resizing) states[count++] = 3;
            if (!Event(state->role, 0).word(width).word(height).array(states, count * sizeof(uint32_t)).send(backend))
                return false;
        }
        const Decoration decoration = state->decoration ? state->preferred_decoration : ClientSide;
        if (state->decoration && !state->decoration_configured)
        {
            if (!Event(state->decoration, 0).word(decoration).send(backend)) return false;
            state->decoration_configured = true;
        }
        state->configures[state->configure_count++] = {next_serial(), decoration};
        state->configured = true;
        return Event(state->xdg, 0).word(serial).send(backend);
    }
    bool output(uint32_t id, uint32_t version)
    {
        if (!Event(id, 0).word(0).word(0).word(300).word(200).word(0)
                .string("XJ380").string("Native desktop").word(0).send(backend) ||
            !Event(id, 1).word(3).word(backend.output_width).word(backend.output_height).word(60000).send(backend))
            return false;
        return version < 2 || (Event(id, 3).word(1).send(backend) && Event(id, 2).send(backend));
    }
    bool registry(uint32_t id)
    {
        for (const auto &global : globals)
        {
            if (global.kind == Seat && !seat_available()) continue;
            if (global.kind == DmabufFactory && !dmabuf_available()) continue;
            if (global.kind == Drm && !render_node[0]) continue;
            if (global.kind == RelativeManager && (!relative_pointer_enabled || !seat_available())) continue;
            if (global.kind == ConstraintsManager && (!pointer_lock.lock || !seat_available())) continue;
            if (global.kind == DecorationManager && !server_decorations) continue;
            if (global.kind == TextInputManager && (!text_input.update || !seat_available())) continue;
            if (global.kind == PresentationManager && !presentation.present) continue;
            if (!Event(id, 0).word(global.name).string(global.interface).word(global_version(global)).send(backend))
                return false;
        }
        return true;
    }
    struct Layer
    {
        uint32_t id;
        int64_t  x, y;
    };
    bool layers(uint32_t id, int64_t x, int64_t y, Layer *items, unsigned &count, unsigned depth = 0)
    {
        Surface *state = surface(id);
        if (!state || !state->current || state->dismissed) return true;
        if (depth >= tree_depth_limit) return reject(id, 2, "surface tree depth limit");
        for (unsigned i = 0; i < state->layout.count; ++i)
        {
            const Placement &item = state->layout.items[i];
            if (item.surface == id)
            {
                if (count == object_limit) return reject(id, 2, "surface tree size limit");
                items[count++] = {id, x, y};
            }
            else if (!layers(item.surface, x + item.x, y + item.y, items, count, depth + 1))
                return false;
        }
        uint64_t order = 0;
        for (;;)
        {
            uint32_t target   = 0;
            uint64_t selected = ~uint64_t(0);
            for (uint32_t child = 2; child < object_limit; ++child)
            {
                Surface *popup = surface(child);
                if (popup && popup->popup_parent == id && popup->role && !popup->dismissed &&
                    popup->popup_order > order && popup->popup_order < selected)
                {
                    target   = child;
                    selected = popup->popup_order;
                }
            }
            if (!target) break;
            Surface *popup = surface(target);
            if (!layers(target, x + state->x + int64_t(popup->popup_x) - popup->x,
                        y + state->y + int64_t(popup->popup_y) - popup->y, items, count, depth + 1))
                return false;
            order = selected;
        }
        return true;
    }
    bool readable_pixels(uint32_t id, Surface *state)
    {
        if (!state->capture) return true;
        if (!backend.dmabuf->read_capture) return reject(id, 2, "immutable GPU capture read unavailable");
        if (state->pixel_bytes > pool_limit - retained_bytes) return reject(id, 2, "composition pixel limit");
        auto *pixels = static_cast<uint8_t *>(malloc(state->pixel_bytes));
        if (!pixels) return reject(id, 2, "composition pixel allocation failed");
        if (!backend.dmabuf->read_capture(backend.context, state->capture, pixels))
        {
            free(pixels);
            return reject(id, 2, "immutable GPU capture read failed");
        }
        backend.dmabuf->release_capture(backend.context, state->capture);
        state->capture = nullptr;
        state->pixels  = pixels;
        return true;
    }
    bool present_tree(uint32_t id)
    {
        Surface *state = surface(id);
        if (!state) return true;
        if (!state->current || (!state->role && !(state->x11 && state->x11_mapped)))
        {
            backend.hide(backend.context, id);
            return true;
        }
        auto *items = static_cast<Layer *>(malloc(object_limit * sizeof(Layer)));
        if (!items) return reject(id, 2, "composition layer allocation failed");
        unsigned count   = 0;
        bool     success = layers(id, 0, 0, items, count);
        if (!success || !count)
        {
            free(items);
            return success;
        }
        int64_t left = 0, top = 0;
        int64_t right = surface_width(state), bottom = surface_height(state);
        bool    compose = count > 1 || state->viewport.source_set || state->viewport.destination_set;
        for (unsigned i = 0; i < count; ++i)
        {
            Surface *layer = surface(items[i].id);
            compose        |= layer->viewport.source_set || layer->viewport.destination_set;
            if (items[i].x < left) left = items[i].x;
            if (items[i].y < top) top = items[i].y;
            int64_t r = items[i].x + surface_width(layer);
            int64_t b = items[i].y + surface_height(layer);
            if (r > right) right = r;
            if (b > bottom) bottom = b;
        }
        // Explicit xdg geometry crops the root/subsurface window, but popups
        // remain visible outside it. The bounded canvas also carries a separate
        // surface origin so native input never confuses pixels with coordinates.
        if (state->width)
        {
            if (left < state->x) left = state->x;
            if (top < state->y) top = state->y;
            if (right > int64_t(state->x) + state->width) right = int64_t(state->x) + state->width;
            if (bottom > int64_t(state->y) + state->height) bottom = int64_t(state->y) + state->height;
            for (unsigned i = 0; i < count; ++i)
            {
                Surface *layer = surface(items[i].id);
                if (!layer->popup_role) continue;
                if (items[i].x < left) left = items[i].x;
                if (items[i].y < top) top = items[i].y;
                int64_t r = items[i].x + surface_width(layer);
                int64_t b = items[i].y + surface_height(layer);
                if (r > right) right = r;
                if (b > bottom) bottom = b;
            }
        }
        if (right <= left || bottom <= top || right - left > 8192 || bottom - top > 8192 || left < -0x7fffff ||
            top < -0x7fffff || right > 0x7fffff || bottom > 0x7fffff)
        {
            free(items);
            return reject(id, 2, "invalid compound window geometry");
        }
        Frame    frame        = {state->pixels,
                                 state->current->width,
                                 state->current->height,
                                 state->current->width * 4,
                                 state->current->format,
                                 state->scale,
                                 int32_t(left),
                                 int32_t(top),
                                 int32_t(right - left),
                                 int32_t(bottom - top),
                                 state->title,
                                 state->x11 ? (state->x11_decorated ? ServerSide : ClientSide)
                                            : (state->decoration && state->acknowledged_decoration == ServerSide
                                                   ? ServerSide
                                                   : ClientSide),
                                 state->capture,
                                 int32_t(left),
                                 int32_t(top)};
        uint8_t *canvas       = nullptr;
        size_t   canvas_bytes = 0;
        if (compose)
        {
            size_t bytes = size_t(right - left) * size_t(bottom - top) * 4;
            if (bytes > pool_limit - retained_bytes)
            {
                free(items);
                return reject(id, 2, "composition pixel limit");
            }
            canvas = static_cast<uint8_t *>(calloc(1, bytes));
            if (!canvas)
            {
                free(items);
                return reject(id, 2, "composition allocation failed");
            }
            retained_bytes += bytes;
            canvas_bytes    = bytes;
            for (unsigned i = 0; i < count && success; ++i)
            {
                Surface *layer = surface(items[i].id);
                success        = readable_pixels(items[i].id, layer);
                if (!success) break;
                int64_t x0 = items[i].x > left ? items[i].x : left;
                int64_t y0 = items[i].y > top ? items[i].y : top;
                int64_t x1 = items[i].x + surface_width(layer);
                int64_t y1 = items[i].y + surface_height(layer);
                if (x1 > right) x1 = right;
                if (y1 > bottom) y1 = bottom;
                for (int64_t y = y0; y < y1; ++y)
                    for (int64_t x = x0; x < x1; ++x)
                    {
                        uint32_t       source_x = source_pixel(layer, uint32_t(x - items[i].x), true);
                        uint32_t       source_y = source_pixel(layer, uint32_t(y - items[i].y), false);
                        const uint8_t *source =
                            layer->pixels + (size_t(source_y) * layer->current->width + source_x) * 4;
                        uint8_t *destination = canvas + (size_t(y - top) * size_t(right - left) + size_t(x - left)) * 4;
                        unsigned alpha       = layer->current->format == 1 ? 255 : source[3];
                        for (unsigned channel = 0; channel < 3; ++channel)
                        {
                            unsigned value       = source[channel] + (destination[channel] * (255 - alpha) + 127) / 255;
                            destination[channel] = uint8_t(value > 255 ? 255 : value);
                        }
                        destination[3] = uint8_t(alpha + (destination[3] * (255 - alpha) + 127) / 255);
                    }
            }
            frame.pixels  = canvas;
            frame.capture = nullptr;
            frame.width   = uint32_t(right - left);
            frame.height  = uint32_t(bottom - top);
            frame.stride  = frame.width * 4;
            frame.format  = 0;
            frame.scale   = 1;
            frame.x = frame.y = 0;
        }
        // Group exactly the committed layers used in this immutable canvas.
        // Pending requests and synchronized children not yet applied are absent.
        PresentationGroup *group = nullptr;
        if (success && feedback_count)
        {
            for (unsigned i = 0; i < count; ++i)
            {
                Surface *layer = surface(items[i].id);
                if (items[i].x >= right || items[i].y >= bottom ||
                    items[i].x + surface_width(layer) <= left || items[i].y + surface_height(layer) <= top) continue;
                for (uint32_t feedback_id = 2; feedback_id < object_limit; ++feedback_id)
                {
                    Object *object = lookup(feedback_id, PresentationFeedbackObject);
                    if (!object || object->parent != items[i].id) continue;
                    auto *feedback = static_cast<PresentationFeedback *>(object->data);
                    if (!feedback->commit || feedback->commit != layer->feedback_commit || feedback->group) continue;
                    if (!group)
                    {
                        group = static_cast<PresentationGroup *>(calloc(1, sizeof(PresentationGroup)));
                        if (!group) { success = reject(id, 2, "presentation group allocation failed"); break; }
                        group->next = presentation_groups;
                        presentation_groups = group;
                    }
                    feedback->group = group;
                    ++group->references;
                }
                if (!success) break;
            }
        }
        if (success && !(group ? presentation.present(backend.context, id, frame, &group->ticket)
                              : backend.present(backend.context, id, frame)))
            success = reject(id, 2, "native presentation failed");
        if (group && !group->ticket)
        {
            for (uint32_t feedback_id = 2; feedback_id < object_limit; ++feedback_id)
            {
                Object *object = lookup(feedback_id, PresentationFeedbackObject);
                if (object && static_cast<PresentationFeedback *>(object->data)->group == group)
                    success = finish_feedback(feedback_id, nullptr) && success;
            }
            presentation_groups = group->next;
            free(group);
        }
        free(canvas);
        retained_bytes -= canvas_bytes;
        for (unsigned i = 0; success && i < count; ++i)
        {
            Surface *layer = surface(items[i].id);
            if (!layer->entered)
                for (uint32_t output_id = 2; output_id < object_limit; ++output_id)
                    if (lookup(output_id, Output) && !Event(items[i].id, 0).word(output_id).send(backend))
                    {
                        success = false;
                        break;
                    }
            layer->entered = true;
        }
        free(items);
        return success;
    }
    bool cache_commit(uint32_t id, Surface *state)
    {
        if (state->role && !state->configured && !configure(id, state)) return false;
        if (state->attached && state->pending && state->xdg && (!state->role || !state->acknowledged))
            return reject(state->xdg, 3, "buffer committed before configure acknowledgement");
        if (!state->cached)
        {
            if (cached_count == object_limit) return reject(id, 2, "surface cache count limit");
            state->cached = static_cast<Surface *>(calloc(1, sizeof(Surface)));
            if (!state->cached) return reject(id, 2, "surface cache allocation failed");
            ++cached_count;
        }
        Surface *cached = state->cached;
        if (!discard_feedback(cached->feedback_commit)) return false;
        cached->feedback_commit = 0;
        for (uint32_t feedback_id = 2; feedback_count && feedback_id < object_limit; ++feedback_id)
        {
            Object *object = lookup(feedback_id, PresentationFeedbackObject);
            if (object && object->parent == id)
            {
                auto *feedback = static_cast<PresentationFeedback *>(object->data);
                if (!feedback->commit)
                {
                    if (!cached->feedback_commit)
                    {
                        if (++next_commit == 0) return reject(id, 2, "presentation commit counter exhausted");
                        cached->feedback_commit = next_commit;
                    }
                    feedback->commit = cached->feedback_commit;
                }
            }
        }
        Buffer  *buffer = state->attached ? state->pending : cached->attached ? cached->current : state->current;
        if (buffer && (buffer->width % state->pending_scale || buffer->height % state->pending_scale))
            return reject(id, 2, "buffer dimensions are not divisible by scale");
        if (!validate_viewport(state->viewport_object, state->pending_viewport, buffer, state->pending_scale))
            return false;
        if (cached->callback_count + state->callback_count > 32) return reject(id, 2, "cached frame callback limit");
        if (!copy_layout(cached->layout, state->pending_layout)) return false;
        cached->scale         = state->pending_scale;
        cached->viewport      = state->pending_viewport;
        cached->x             = state->pending_x;
        cached->y             = state->pending_y;
        cached->width         = state->pending_width;
        cached->height        = state->pending_height;
        cached->input_limited = state->pending_input_limited;
        cached->input         = state->pending_input;
        if (state->attached)
        {
            if (buffer && !copy_pixels(id, cached, buffer)) return false;
            if (!buffer) clear_pixels(cached);
            release(cached->current);
            cached->current  = state->pending;
            state->pending   = nullptr;
            state->attached  = false;
            cached->attached = true;
            if (buffer && buffer->id && !Event(buffer->id, 0).send(backend)) return false;
        }
        memcpy(cached->callbacks + cached->callback_count, state->callbacks, state->callback_count * sizeof(uint32_t));
        cached->callback_count += state->callback_count;
        state->callback_count   = 0;
        for (uint32_t child = 2; pointer_lock.lock && child < object_limit; ++child)
        {
            Object *object = this->object(child);
            if (!object || (object->kind != LockedPointer && object->kind != ConfinedPointer) || object->parent != id)
                continue;
            auto *constraint = static_cast<Constraint *>(object->data);
            if (constraint->region_pending)
            {
                constraint->cached_limited = constraint->pending_limited;
                constraint->cached_pending = true;
                constraint->region_pending = false;
            }
        }
        return capture_children(id, cached);
    }
    bool apply_snapshot(uint32_t id, Surface *cached, unsigned depth = 0)
    {
        Surface *state = surface(id);
        if (!state)
        {
            free_snapshot(cached);
            return true;
        }
        // Each dependency is captured at its parent's commit, not at eventual
        // application. A later grandchild commit must not travel backwards in
        // time into an already cached parent content update.
        if (cached)
        {
            if (!discard_feedback(state->feedback_commit)) { free_snapshot(cached); return false; }
            state->feedback_commit = cached->feedback_commit;
            cached->feedback_commit = 0;
            if (cached->attached)
            {
                release(state->current);
                clear_pixels(state);
                state->current      = cached->current;
                cached->current     = nullptr;
                state->pixels       = cached->pixels;
                cached->pixels      = nullptr;
                state->capture      = cached->capture;
                cached->capture     = nullptr;
                state->pixel_bytes  = cached->pixel_bytes;
                cached->pixel_bytes = 0;
            }
            state->scale         = cached->scale;
            state->viewport      = cached->viewport;
            if (state->current && (state->current->width % state->scale || state->current->height % state->scale))
            {
                free_snapshot(cached);
                return reject(id, 2, "buffer dimensions are not divisible by scale");
            }
            if (!validate_viewport(state->viewport_object, state->viewport, state->current, state->scale))
            {
                free_snapshot(cached);
                return false;
            }
            state->x             = cached->x;
            state->y             = cached->y;
            state->width         = cached->width;
            state->height        = cached->height;
            state->input_limited = cached->input_limited;
            state->input         = cached->input;
            free(state->layout.items);
            state->layout  = cached->layout;
            cached->layout = {};
            for (uint32_t child = 2; pointer_lock.lock && child < object_limit; ++child)
            {
                Object *object = this->object(child);
                if (!object || (object->kind != LockedPointer && object->kind != ConfinedPointer) ||
                    object->parent != id)
                    continue;
                auto *constraint = static_cast<Constraint *>(object->data);
                if (constraint->cached_pending)
                {
                    constraint->limited        = constraint->cached_limited;
                    constraint->cached_pending = false;
                }
            }
            if (cached->attached && !state->current)
            {
                if (!clear_focus(id))
                {
                    free_snapshot(cached);
                    return false;
                }
                state->configured = state->acknowledged = state->entered = false;
                state->configure_count                                   = 0;
                state->configure_width = state->configure_height = 0;
                state->maximized = state->resizing = false;
            }
            for (unsigned i = 0; i < cached->callback_count; ++i)
            {
                uint32_t callback = cached->callbacks[i];
                if (!Event(callback, 0).word(backend.milliseconds(backend.context)).send(backend) || !deleted(callback))
                {
                    free_snapshot(cached);
                    return false;
                }
            }
            while (cached->children)
            {
                CachedChild *child = cached->children;
                cached->children   = child->next;
                bool applied       = depth < tree_depth_limit && apply_snapshot(child->id, child->state, depth + 1);
                if (depth >= tree_depth_limit) free_snapshot(child->state);
                free(child);
                if (!applied)
                {
                    free_snapshot(cached);
                    return false;
                }
            }
            free_snapshot(cached);
        }
        return true;
    }
    bool apply_cached(uint32_t id)
    {
        Surface *state = surface(id);
        if (!state || !state->cached) return true;
        Surface *snapshot = state->cached;
        state->cached     = nullptr;
        return apply_snapshot(id, snapshot);
    }
    bool commit(uint32_t id, Surface *state)
    {
        if (state->xdg && !state->role) return reject(state->xdg, 1, "xdg surface has no role");
        if (state->popup_role && state->dismissed && state->attached && state->pending)
            return reject(state->xdg, 4, "buffer committed to dismissed popup");
        if (state->popup_role && state->attached && state->pending)
        {
            Surface *parent = surface(state->popup_parent);
            if (!parent || !parent->current || parent->dismissed || !parent->role)
                return reject(objects[state->xdg]->factory, 3, "popup parent is not mapped");
        }
        if (!cache_commit(id, state)) return false;
        if (effectively_synchronized(id)) return true;
        if (!apply_cached(id)) return false;
        uint32_t target = root(id);
        if (target && !present_tree(target)) return false;
        uint32_t grab = top_grab(target);
        if (grab && !keyboard_focus(grab)) return false;
        return update_constraints();
    }
    void detach_subsurface(uint32_t id, Surface *state)
    {
        Surface *parent = surface(state->parent);
        if (parent)
        {
            remove_child(parent->layout, id);
            remove_child(parent->pending_layout, id);
            if (parent->cached) remove_child(parent->cached->layout, id);
        }
        state->parent     = 0;
        state->subsurface = 0;
        state->entered    = false;
    }
    bool discard_snapshot_callbacks(Surface *snapshot)
    {
        for (unsigned i = 0; i < snapshot->callback_count; ++i)
            if (!deleted(snapshot->callbacks[i])) return false;
        snapshot->callback_count = 0;
        for (CachedChild *child = snapshot->children; child; child = child->next)
            if (!discard_snapshot_callbacks(child->state)) return false;
        return true;
    }
    bool discard_callbacks(Surface *state)
    {
        for (unsigned i = 0; i < state->callback_count; ++i)
            if (!deleted(state->callbacks[i])) return false;
        state->callback_count = 0;
        return !state->cached || discard_snapshot_callbacks(state->cached);
    }
    bool dismiss_popup(uint32_t id)
    {
        Surface *state = surface(id);
        if (!state || state->dismissed) return true;
        // Dismiss nested popups in reverse creation order before the parent.
        for (;;)
        {
            uint32_t target = 0;
            uint64_t order  = 0;
            for (uint32_t child = 2; child < object_limit; ++child)
            {
                Surface *popup = surface(child);
                if (popup && popup->popup_parent == id && popup->role && !popup->dismissed &&
                    popup->popup_order > order)
                {
                    target = child;
                    order  = popup->popup_order;
                }
            }
            if (!target) break;
            if (!dismiss_popup(target)) return false;
        }
        state->dismissed = true;
        state->grabbed   = false;
        return clear_focus(id) && (!state->role || Event(state->role, 1).send(backend));
    }
    static int direction(uint32_t value, bool horizontal)
    {
        if (horizontal)
        {
            if (value == 3 || value == 5 || value == 6) return -1;
            if (value == 4 || value == 7 || value == 8) return 1;
        }
        else
        {
            if (value == 1 || value == 5 || value == 7) return -1;
            if (value == 2 || value == 6 || value == 8) return 1;
        }
        return 0;
    }
    bool position_popup(uint32_t id, Surface *state, const Positioner &positioner, Surface *parent)
    {
        if (positioner.width <= 0 || positioner.height <= 0 || positioner.anchor_width <= 0 ||
            positioner.anchor_height <= 0)
            return reject(id, 5, "incomplete popup positioner");
        int64_t origins[] = {positioner.x, positioner.y};
        int64_t lengths[] = {positioner.anchor_width, positioner.anchor_height};
        int64_t sizes[]   = {positioner.width, positioner.height};
        int64_t offsets[] = {positioner.offset_x, positioner.offset_y};
        // The embedding window is our work area. Do not pretend to know its
        // native desktop position, which the portable backend does not expose.
        int64_t bounds[] = {parent->width     ? parent->width
                            : parent->current ? surface_width(parent)
                                              : backend.output_width,
                            parent->height    ? parent->height
                            : parent->current ? surface_height(parent)
                                              : backend.output_height};
        if (positioner.x < 0 || positioner.y < 0 || int64_t(positioner.x) + positioner.anchor_width > bounds[0] ||
            int64_t(positioner.y) + positioner.anchor_height > bounds[1])
            return reject(id, 5, "anchor rectangle extends outside parent geometry");
        int64_t positions[2];
        for (unsigned axis = 0; axis < 2; ++axis)
        {
            int  anchor = direction(positioner.anchor, axis == 0), gravity = direction(positioner.gravity, axis == 0);
            auto locate = [&](int a, int g) {
                return origins[axis] +
                       (a < 0   ? 0
                        : a > 0 ? lengths[axis]
                                : lengths[axis] / 2) +
                       (g < 0   ? -sizes[axis]
                        : g > 0 ? 0
                                : -sizes[axis] / 2) +
                       offsets[axis];
            };
            int64_t position    = locate(anchor, gravity);
            bool    constrained = position < 0 || position + sizes[axis] > bounds[axis];
            if (constrained && (positioner.adjustment & (4U << axis)))
            {
                int64_t flipped = locate(-anchor, -gravity);
                if (flipped >= 0 && flipped + sizes[axis] <= bounds[axis]) position = flipped;
            }
            if ((position < 0 || position + sizes[axis] > bounds[axis]) && (positioner.adjustment & (1U << axis)))
            {
                if (position + sizes[axis] > bounds[axis]) position = bounds[axis] - sizes[axis];
                if (position < 0) position = 0;
            }
            if ((position < 0 || position + sizes[axis] > bounds[axis]) && (positioner.adjustment & (16U << axis)))
            {
                int64_t end = position + sizes[axis];
                if (position < 0) position = 0;
                if (end > bounds[axis]) end = bounds[axis];
                if (end > position) sizes[axis] = end - position;
            }
            if (position < -0x7fffff || position > 0x7fffff || sizes[axis] > 8192)
                return reject(id, 5, "popup geometry limit");
            positions[axis] = position;
        }
        state->positioner   = positioner;
        state->popup_x      = int32_t(positions[0]);
        state->popup_y      = int32_t(positions[1]);
        state->popup_width  = int32_t(sizes[0]);
        state->popup_height = int32_t(sizes[1]);
        return true;
    }

    bool dispatch(uint32_t id, unsigned opcode, Reader &reader)
    {
        Object *object = this->object(id);
        auto malformed = [&]() { return reject(id, 1, "invalid request or arguments"); };
        switch (object->kind)
        {
        case Display:
        {
            uint32_t child = reader.word();
            if (!reader.done() || opcode > 1) return malformed();
            if (!add(child, opcode ? Registry : Callback)) return false;
            return opcode ? registry(child) : (Event(child, 0).word(next_serial()).send(backend) && deleted(child));
        }
        case Registry:
        {
            uint32_t name = reader.word();
            const char *interface = reader.string();
            uint32_t version = reader.word(), child = reader.word();
            if (opcode || !reader.done()) return malformed();
            for (const auto &global : globals)
            {
                if (name != global.name) continue;
                if (global.kind == Seat && !seat_available()) return reject(id, 0, "seat input is unavailable");
                if (global.kind == DmabufFactory && !dmabuf_available()) return reject(id, 0, "GPU import is unavailable");
                if (global.kind == Drm && !render_node[0]) return reject(id, 0, "DRM discovery is unavailable");
                if (global.kind == PresentationManager && !presentation.present)
                    return reject(id, 0, "presentation completion is unavailable");
                if (global.kind == RelativeManager && (!relative_pointer_enabled || !seat_available()))
                    return reject(id, 0, "relative pointer input is unavailable");
                if (global.kind == ConstraintsManager && (!pointer_lock.lock || !seat_available()))
                    return reject(id, 0, "native pointer capture is unavailable");
                if (global.kind == DecorationManager && !server_decorations)
                    return reject(id, 0, "server decorations are unavailable");
                if (global.kind == TextInputManager && (!text_input.update || !seat_available()))
                    return reject(id, 0, "text input is unavailable");
                if (strcmp(interface, global.interface) || !version || version > global_version(global))
                    return malformed();
                if (!add(child, global.kind, version)) return false;
                if (global.kind == Shm)
                    return Event(child, 0).word(0).send(backend) && Event(child, 0).word(1).send(backend);
                if (global.kind == DmabufFactory && version < dmabuf_feedback_version)
                {
                    for (const auto &entry : dmabuf_formats)
                    {
                        if (!Event(child, 0).word(entry.fourcc).send(backend)) return false;
                        if (version >= 3 && !Event(child, 1).word(entry.fourcc)
                                .word(uint32_t(entry.modifier >> 32)).word(uint32_t(entry.modifier)).send(backend))
                            return false;
                    }
                }
                if (global.kind == Drm)
                {
                    // Mesa's published wayland-drm v2 protocol. Render nodes
                    // need no master authentication. No authenticated event
                    // or legacy GEM-name capability is fabricated here.
                    return Event(child, 0).string(render_node).send(backend) &&
                           Event(child, 1).word(argb8888).send(backend) &&
                           Event(child, 1).word(abgr8888).send(backend) &&
                           Event(child, 1).word(xrgb8888).send(backend) &&
                           Event(child, 1).word(xbgr8888).send(backend) &&
                           (version < 2 || Event(child, 3).word(1).send(backend));
                }
                if (global.kind == Output) return output(child, version);
                if (global.kind == PresentationManager)
                    return Event(child, 0).word(presentation.clock_id).send(backend);
                if (global.kind == Seat)
                    return Event(child, 0).word(3).send(backend) &&
                           (version < 2 || Event(child, 1).string("XJ380 native seat").send(backend));
                return true;
            }
            return reject(id, 0, "unknown global");
        }
        case PresentationManager:
        {
            if (!opcode && reader.done()) return deleted(id);
            const uint32_t target = reader.word(), child = reader.word();
            if (opcode != 1 || !reader.done() || !surface(target)) return malformed();
            if (feedback_count == 256) return reject(id, 2, "presentation feedback limit");
            Object *created = add(child, PresentationFeedbackObject, 1, target);
            if (!created) return false;
            created->data = calloc(1, sizeof(PresentationFeedback));
            if (!created->data) return reject(id, 2, "presentation feedback allocation failed");
            ++feedback_count;
            return true;
        }
        case TextInputManager:
        {
            if (!opcode && reader.done()) return deleted(id);
            if (opcode != 1) return malformed();
            const uint32_t child = reader.word(), seat = reader.word();
            if (!reader.done() || !lookup(seat, Seat)) return malformed();
            Object *created = add(child, TextInputObject);
            if (!created) return false;
            created->data = calloc(1, sizeof(TextInput));
            if (!created->data) return reject(id, 2, "text input allocation failed");
            return !keyboard_surface || Event(child, 0).word(keyboard_surface).send(backend);
        }
        case TextInputObject:
        {
            auto *input = static_cast<TextInput *>(object->data);
            if (!opcode && reader.done())
            {
                if (active_text_input == id) deactivate_text_input();
                free(input);
                return deleted(id);
            }
            if ((opcode == 1 || opcode == 2) && reader.done())
            {
                input->pending = {};
                input->pending.enabled = opcode == 1;
            }
            else if (opcode == 3)
            {
                // This backend has no surrounding-text consumer. Validate the
                // wire string and byte positions without retaining its contents.
                const char *text = reader.string();
                const uint32_t cursor = reader.word(), anchor = reader.word();
                const size_t length = strlen(text);
                if (!reader.done() || length > 4000 || !ime_utf8_valid(text, length + 1) ||
                    cursor > length || anchor > length || (text[cursor] & 0xc0) == 0x80 ||
                    (text[anchor] & 0xc0) == 0x80) return malformed();
                return true;
            }
            else if (opcode == 4) // Change cause only concerns surrounding text.
            {
                const uint32_t cause = reader.word();
                return (reader.done() && cause <= 1) || malformed();
            }
            else if (opcode == 5)
            {
                const uint32_t hint = reader.word(), purpose = reader.word();
                if (!reader.done()) return malformed();
                constexpr uint32_t hidden = 0x40, sensitive = 0x80, password = 8, pin = 9;
                input->pending.password = (hint & (hidden | sensitive)) || purpose == password || purpose == pin;
            }
            else if (opcode == 6)
            {
                input->pending.x = int32_t(reader.word());
                input->pending.y = int32_t(reader.word());
                input->pending.width = int32_t(reader.word());
                input->pending.height = int32_t(reader.word());
                if (!reader.done() || input->pending.width < 0 || input->pending.height < 0) return malformed();
            }
            else if (opcode == 7 && reader.done())
            {
                commit_input_state(id, input);
                return true;
            }
            else return malformed();
            input->changed = true;
            return true;
        }
        case DecorationManager:
        {
            if (!opcode && reader.done()) return deleted(id);
            if (opcode != 1) return malformed();
            const uint32_t child = reader.word(), toplevel = reader.word();
            Object *role = lookup(toplevel, Toplevel);
            if (!reader.done() || !role) return malformed();
            Surface *state = surface(role->parent);
            if (state->decoration) return reject(id, 1, "toplevel already has a decoration object");
            if (state->current || state->pending) return reject(id, 0, "toplevel already has a buffer");
            if (!add(child, ToplevelDecoration, 1, role->parent)) return false;
            state->decoration = child;
            state->preferred_decoration = ServerSide;
            state->decoration_configured = false;
            return !state->configured || configure(role->parent, state);
        }
        case ToplevelDecoration:
        {
            Surface *state = surface(object->parent);
            if (!opcode && reader.done())
            {
                state->decoration = 0;
                state->acknowledged_decoration = ClientSide;
                return deleted(id);
            }
            const uint32_t mode = opcode == 1 ? reader.word() : uint32_t(ServerSide);
            if ((opcode != 1 && opcode != 2) || !reader.done() || (mode != ClientSide && mode != ServerSide))
                return malformed();
            if (state->preferred_decoration != mode)
            {
                state->preferred_decoration = Decoration(mode);
                state->decoration_configured = false;
            }
            return !state->configured || configure(object->parent, state);
        }
        case ConstraintsManager:
        {
            if (!opcode && reader.done()) return deleted(id);
            if (opcode != 1 && opcode != 2) return malformed();
            uint32_t child = reader.word(), target = reader.word(), pointer = reader.word();
            uint32_t region = reader.word(), lifetime = reader.word();
            if (!reader.done() || !surface(target) || !lookup(pointer, PointerObject) ||
                (region && !lookup(region, Region)) || (lifetime != 1 && lifetime != 2)) return malformed();
            for (uint32_t index = 2; index < object_limit; ++index)
            {
                Object *existing = this->object(index);
                if (existing && (existing->kind == LockedPointer || existing->kind == ConfinedPointer) &&
                    existing->parent == target && !static_cast<Constraint *>(existing->data)->defunct)
                    return reject(id, 1, "pointer already constrained on this surface");
            }
            Object *created = add(child, opcode == 1 ? LockedPointer : ConfinedPointer, 1, target);
            if (!created) return false;
            auto *constraint = static_cast<Constraint *>(calloc(1, sizeof(Constraint)));
            if (!constraint) return reject(id, 2, "pointer constraint allocation failed");
            constraint->lifetime = lifetime;
            constraint->limited = region != 0;
            created->data = constraint;
            // Regional lock/confinement requests may legally remain pending.
            // Never claim native confinement that the adapter cannot enforce.
            return update_constraints();
        }
        case LockedPointer:
        case ConfinedPointer:
        {
            auto *constraint = static_cast<Constraint *>(object->data);
            if (!opcode && reader.done())
            {
                if (!unlock_constraint(id, object, false)) return false;
                free(constraint);
                return deleted(id);
            }
            if (object->kind == LockedPointer && opcode == 1)
            {
                reader.word(); reader.word(); // Optional cursor placement hint; no warp policy.
                return reader.done() || malformed();
            }
            if (opcode == (object->kind == LockedPointer ? 2U : 1U))
            {
                uint32_t region = reader.word();
                if (!reader.done() || (region && !lookup(region, Region))) return malformed();
                constraint->pending_limited = region != 0;
                constraint->region_pending = true;
                return true;
            }
            return malformed();
        }
        case RelativeManager:
        {
            if (!opcode && reader.done()) return deleted(id);
            if (opcode != 1) return malformed();
            uint32_t child = reader.word(), pointer_id = reader.word();
            Object *pointer = lookup(pointer_id, PointerObject);
            if (!reader.done() || !pointer) return malformed();
            // The extension shares the native seat's focus. Releasing or
            // reusing its factory/pointer ID must not retarget its lifetime.
            return add(child, RelativePointer, 1, pointer->parent) != nullptr;
        }
        case RelativePointer:
            if (!opcode && reader.done()) return deleted(id);
            return malformed();
        case Drm:
        {
            if (opcode == 0) return reject(id, 0, "render node does not use DRM master authentication");
            if (opcode == 1 || opcode == 2) return reject(id, 2, "GEM name import is unavailable");
            if (opcode != 3 || object->version < 2) return malformed();
            uint32_t child = reader.word();
            Parameters params = {};
            params.fd = -1;
            auto &d = params.image;
            d.width = reader.word(); d.height = reader.word(); d.format = reader.word();
            d.offset = reader.word(); d.stride = reader.word();
            uint32_t offset1 = reader.word(), stride1 = reader.word();
            uint32_t offset2 = reader.word(), stride2 = reader.word();
            d.modifier = implicit_modifier;
            if (!reader.done()) return malformed();
            if (offset1 || stride1 || offset2 || stride2) return reject(id, 1, "only a single PRIME plane is supported");
            params.fd = descriptors[0];
            memmove(descriptors, descriptors + 1, --descriptor_count * sizeof(int));
            bool success = create_dmabuf(id, &params, child, true);
            if (params.fd >= 0) backend.close_fd(backend.context, params.fd);
            return success;
        }
        case DmabufFactory:
        {
            if (!opcode && reader.done()) return deleted(id);
            uint32_t child = reader.word();
            if (opcode == 2 || opcode == 3)
            {
                if (object->version < dmabuf_feedback_version) return malformed();
                if (opcode == 3 && !lookup(reader.word(), SurfaceObject)) return malformed();
                if (!reader.done()) return malformed();
                return add(child, DmabufFeedback, object->version) && send_dmabuf_feedback(child);
            }
            if (opcode != 1 || !reader.done()) return malformed();
            Object *created = add(child, DmabufParams, object->version);
            if (!created) return false;
            auto *params = static_cast<Parameters *>(calloc(1, sizeof(Parameters)));
            if (!params) return reject(id, 2, "GPU parameters allocation failed");
            params->fd = -1;
            created->data = params;
            return true;
        }
        case DmabufFeedback:
            if (!opcode && reader.done()) return deleted(id);
            return malformed();
        case DmabufParams:
        {
            auto *params = static_cast<Parameters *>(object->data);
            if (!opcode && reader.done()) { release_parameters(params); return deleted(id); }
            if (params->used) return reject(id, 0, "GPU parameters already used");
            if (opcode == 1)
            {
                uint32_t plane = reader.word(), offset = reader.word(), stride = reader.word();
                uint64_t modifier = uint64_t(reader.word()) << 32;
                modifier |= reader.word();
                if (!reader.done()) return malformed();
                if (plane) return reject(id, 1, "only plane zero is supported");
                if (params->fd >= 0) return reject(id, 2, "duplicate plane");
                params->fd = descriptors[0];
                memmove(descriptors, descriptors + 1, --descriptor_count * sizeof(int));
                params->image.offset = offset; params->image.stride = stride;
                params->image.modifier = object->version >= 3 ? modifier : implicit_modifier;
                return true;
            }
            if (opcode != 2 && (opcode != 3 || object->version < 2)) return malformed();
            uint32_t child = opcode == 3 ? reader.word() : 0;
            params->image.width = reader.word(); params->image.height = reader.word();
            params->image.format = reader.word(); params->image.flags = reader.word();
            if (!reader.done()) return malformed();
            return create_dmabuf(id, params, child, opcode == 3);
        }
        case DataManager:
        {
            uint32_t child = reader.word();
            if (opcode == 0)
            {
                if (!reader.done() || !add(child, DataSourceObject)) return malformed();
                auto *source = static_cast<DataSource *>(calloc(1, sizeof(DataSource)));
                if (!source) return reject(id, 2, "data source allocation failed");
                source->references = 1;
                source->id = child;
                objects[child]->data = source;
                return true;
            }
            if (opcode == 1)
            {
                uint32_t seat = reader.word();
                if (!reader.done() || !lookup(seat, Seat) || !add(child, DataDevice, 1, seat)) return malformed();
                return !keyboard_surface || selection_to_device(child);
            }
            return malformed();
        }
        case DataSourceObject:
        {
            auto *source = static_cast<DataSource *>(object->data);
            if (opcode == 0)
            {
                const char *mime = reader.string();
                if (!reader.done() || !*mime || strlen(mime) >= sizeof(source->mime[0])) return malformed();
                for (unsigned index = 0; index < source->count; ++index)
                    if (!strcmp(mime, source->mime[index])) return true;
                if (source->count == 16) return reject(id, 2, "MIME offer limit");
                strcpy(source->mime[source->count++], mime);
                return true;
            }
            if (opcode == 1 && reader.done())
            {
                if (selection == source)
                {
                    selection = nullptr;
                    release(source);
                    if (!publish_selection()) return false;
                }
                source->id = 0; // Existing offers retain metadata, but cannot send to a reused ID.
                release(source);
                return deleted(id);
            }
            return malformed();
        }
        case DataDevice:
        {
            if (opcode == 0) return reject(id, 0, "drag-and-drop is not supported");
            if (opcode != 1) return malformed();
            uint32_t source_id = reader.word(), serial = reader.word();
            Object *source_object = source_id ? lookup(source_id, DataSourceObject) : nullptr;
            if (!reader.done() || (source_id && !source_object)) return malformed();
            // A background client cannot replace the keyboard selection.
            if (!keyboard_surface || !serial || serial > this->serial) return true;
            auto *source = source_object ? static_cast<DataSource *>(source_object->data) : nullptr;
            if (source == selection) return true;
            DataSource *previous = selection;
            selection = source;
            if (source) ++source->references;
            bool sent = !previous || !previous->id || Event(previous->id, 2).send(backend);
            release(previous);
            return sent && publish_selection();
        }
        case DataOffer:
        {
            auto *source = static_cast<DataSource *>(object->data);
            if (opcode == 2 && reader.done()) { release(source); return deleted(id); }
            if (opcode == 0)
            {
                reader.word();
                const char *mime = reader.string(true);
                if (!reader.done()) return malformed();
                return !source->id || Event(source->id, 0).string(mime).send(backend);
            }
            if (opcode != 1) return malformed();
            const char *mime = reader.string();
            if (!reader.done()) return malformed();
            bool offered = false;
            for (unsigned index = 0; index < source->count; ++index) offered |= !strcmp(mime, source->mime[index]);
            if (!offered) return malformed();
            int fd = descriptors[0];
            memmove(descriptors, descriptors + 1, --descriptor_count * sizeof(int));
            bool sent = !source->id || Event(source->id, 1).string(mime).send_fd(backend, fd);
            backend.close_fd(backend.context, fd);
            return sent;
        }
        case Subcompositor: {
            if (!opcode && reader.done()) return deleted(id);
            if (opcode != 1) return malformed();
            uint32_t child = reader.word(), target = reader.word(), parent_id = reader.word();
            Surface *state = surface(target), *parent = surface(parent_id);
            if (!reader.done() || !state || state->subsurface || state->xdg || state->role || state->popup_role ||
                state->cursor || state->x11)
                return reject(id, 0, "surface already has another role");
            if (!parent || target == parent_id) return reject(id, 1, "invalid subsurface parent");
            uint32_t ancestor = parent_id;
            unsigned depth    = 0;
            for (; ancestor && depth < tree_depth_limit; ++depth)
            {
                if (ancestor == target) return reject(id, 1, "surface tree cycle");
                Surface *candidate = surface(ancestor);
                ancestor           = candidate ? candidate->sub_role ? candidate->parent : candidate->popup_parent : 0;
            }
            if (depth + branch_height(target) > tree_depth_limit) return reject(id, 1, "surface tree depth limit");
            if (!add(child, Subsurface, 1, target) || !insert_child(parent->pending_layout, target)) return false;
            state->sub_role     = true;
            state->subsurface   = child;
            state->parent       = parent_id;
            state->synchronized = true;
            return true;
        }
        case Subsurface: {
            Surface *state = surface(object->parent);
            if (!opcode && reader.done())
            {
                uint32_t target = root(object->parent);
                if (state)
                {
                    if (!clear_focus(object->parent) || !discard_callbacks(state)) return false;
                    for (uint32_t parent_id = 2; parent_id < object_limit; ++parent_id)
                    {
                        Surface *parent = surface(parent_id);
                        if (parent && parent->cached && !forget_snapshot_child(parent->cached, object->parent))
                            return false;
                    }
                    detach_subsurface(object->parent, state);
                    discard_cache(state);
                }
                return deleted(id) && (!target || present_tree(target));
            }
            // Destroyed parents leave an inert object, not a reference to a
            // subsequently reused numeric surface ID.
            if (!state || !state->parent)
            {
                if (opcode == 1)
                {
                    reader.word();
                    reader.word();
                }
                else if (opcode == 2 || opcode == 3)
                    reader.word();
                return (opcode >= 1 && opcode <= 5 && reader.done()) || malformed();
            }
            Surface *parent = surface(state->parent);
            if (opcode == 1)
            {
                int32_t x = int32_t(reader.word()), y = int32_t(reader.word());
                if (!reader.done()) return malformed();
                for (unsigned i = 0; i < parent->pending_layout.count; ++i)
                    if (parent->pending_layout.items[i].surface == object->parent)
                    {
                        parent->pending_layout.items[i].x = x;
                        parent->pending_layout.items[i].y = y;
                    }
                return true;
            }
            if (opcode == 2 || opcode == 3)
            {
                uint32_t sibling = reader.word();
                Layout  &layout  = parent->pending_layout;
                unsigned from = layout.count, to = layout.count;
                for (unsigned i = 0; i < layout.count; ++i)
                {
                    if (layout.items[i].surface == object->parent) from = i;
                    if (layout.items[i].surface == sibling) to = i;
                }
                if (!reader.done() || from == layout.count || to == layout.count || sibling == object->parent)
                    return reject(id, 0, "stack reference is not a sibling or parent");
                Placement item = layout.items[from];
                remove_child(layout, object->parent);
                if (from < to) --to;
                if (opcode == 2) ++to;
                memmove(layout.items + to + 1, layout.items + to, (layout.count - to) * sizeof(Placement));
                layout.items[to] = item;
                ++layout.count;
                return true;
            }
            if ((opcode == 4 || opcode == 5) && reader.done())
            {
                state->synchronized = opcode == 4;
                if (state->synchronized || effectively_synchronized(object->parent)) return true;
                for (uint32_t child = 2; child < object_limit; ++child)
                {
                    Surface *sub = surface(child);
                    if (sub && sub->cached && !release_desynchronized(sub->cached)) return false;
                }
                for (uint32_t child = 2; child < object_limit; ++child)
                {
                    Surface *sub = surface(child);
                    if (sub && sub->subsurface && !effectively_synchronized(child) && !apply_cached(child))
                        return false;
                }
                uint32_t target = root(object->parent);
                return (!target || present_tree(target)) && update_constraints();
            }
            return malformed();
        }
        case Compositor:
        {
            uint32_t child = reader.word();
            if (!reader.done() || opcode > 1) return malformed();
            Object *created = add(child, opcode ? Region : SurfaceObject, opcode ? 1 : object->version);
            if (!created) return false;
            if (!opcode)
            {
                auto *state = static_cast<Surface *>(calloc(1, sizeof(Surface)));
                if (!state) return reject(id, 2, "surface allocation failed");
                state->scale = state->pending_scale = 1;
                strcpy(state->title, "Linux application");
                created->data = state;
                if (!insert_child(state->pending_layout, child) || !copy_layout(state->layout, state->pending_layout))
                    return false;
            }
            else
            {
                created->data = calloc(1, sizeof(InputRegion));
                if (!created->data) return reject(id, 2, "region allocation failed");
            }
            return true;
        }
        case Shm:
        {
            uint32_t child = reader.word();
            int32_t size = int32_t(reader.word());
            if (opcode || !reader.done() || size <= 0 || size_t(size) > pool_limit - mapped_bytes) return malformed();
            int fd = descriptors[0];
            memmove(descriptors, descriptors + 1, --descriptor_count * sizeof(int));
            Object *created = add(child, PoolObject);
            if (!created) { backend.close_fd(backend.context, fd); return false; }
            auto *pool = static_cast<Pool *>(calloc(1, sizeof(Pool)));
            void *mapping = pool ? backend.map(backend.context, fd, size_t(size)) : nullptr;
            if (!mapping)
            {
                free(pool);
                backend.close_fd(backend.context, fd);
                return reject(id, 2, "shared memory mapping failed");
            }
            *pool = {1, fd, size_t(size), mapping};
            mapped_bytes += size_t(size);
            created->data = pool;
            return true;
        }
        case SinglePixelManager:
            if (!opcode && reader.done()) return deleted(id);
            if (opcode != 1) return malformed();
            {
                uint32_t child = reader.word();
                uint32_t red = reader.word(), green = reader.word(), blue = reader.word(), alpha = reader.word();
                if (!reader.done()) return malformed();
                Object *created = add(child, BufferObject);
                auto   *buffer  = created ? static_cast<Buffer *>(calloc(1, sizeof(Buffer))) : nullptr;
                if (!buffer) return reject(id, 2, "single-pixel buffer allocation failed");
                auto component = [](uint32_t value) {
                    // XAPI's freestanding stdint.h does not define UINT32_MAX.
                    return uint8_t((uint64_t(value) * 255 + 0x7fffffffULL) / 0xffffffffULL);
                };
                buffer->references = 1;
                buffer->id         = child;
                buffer->width = buffer->height = 1;
                buffer->stride                 = 4;
                buffer->format                 = 0;
                buffer->single_pixel[0]        = component(blue);
                buffer->single_pixel[1]        = component(green);
                buffer->single_pixel[2]        = component(red);
                buffer->single_pixel[3]        = component(alpha);
                buffer->single                 = true;
                created->data                  = buffer;
                return true;
            }
        case Viewporter:
            if (!opcode && reader.done()) return deleted(id);
            if (opcode != 1) return malformed();
            {
                uint32_t child = reader.word(), target = reader.word();
                Surface *state = surface(target);
                if (!reader.done() || !state || state->viewport_object)
                    return reject(id, 0, "invalid surface or duplicate viewport");
                Object *created = add(child, ViewportObject, 1, target);
                if (!created) return false;
                state->viewport_object = child;
                return true;
            }
        case ViewportObject: {
            Surface *state = surface(object->parent);
            if (!opcode && reader.done())
            {
                if (state && state->viewport_object == id)
                {
                    state->viewport_object  = 0;
                    state->pending_viewport = {};
                }
                return deleted(id);
            }
            if (!state) return reject(id, 3, "viewport surface was destroyed");
            if (opcode == 1)
            {
                int32_t x = int32_t(reader.word()), y = int32_t(reader.word());
                int32_t width = int32_t(reader.word()), height = int32_t(reader.word());
                if (!reader.done()) return malformed();
                if (x == -256 && y == -256 && width == -256 && height == -256)
                    state->pending_viewport.source_set = false;
                else
                {
                    if (x < 0 || y < 0 || width <= 0 || height <= 0)
                        return reject(id, 0, "invalid viewport source rectangle");
                    state->pending_viewport.source_x      = x;
                    state->pending_viewport.source_y      = y;
                    state->pending_viewport.source_width  = width;
                    state->pending_viewport.source_height = height;
                    state->pending_viewport.source_set    = true;
                }
                return true;
            }
            if (opcode == 2)
            {
                int32_t width = int32_t(reader.word()), height = int32_t(reader.word());
                if (!reader.done()) return malformed();
                if (width == -1 && height == -1)
                    state->pending_viewport.destination_set = false;
                else
                {
                    if (width <= 0 || height <= 0 || width > 8192 || height > 8192)
                        return reject(id, 0, "invalid viewport destination size");
                    state->pending_viewport.destination_width  = width;
                    state->pending_viewport.destination_height = height;
                    state->pending_viewport.destination_set    = true;
                }
                return true;
            }
            return malformed();
        }
        case PoolObject:
        {
            auto *pool = static_cast<Pool *>(object->data);
            if (opcode == 1 && reader.done()) { release(pool); return deleted(id); }
            if (opcode == 2)
            {
                int32_t size = int32_t(reader.word());
                if (!reader.done() || size <= 0 || size_t(size) < pool->size ||
                    size_t(size) - pool->size > pool_limit - mapped_bytes) return malformed();
                if (size_t(size) == pool->size) return true;
                void *mapping = backend.map(backend.context, pool->fd, size_t(size));
                if (!mapping) return reject(id, 2, "shared pool growth failed");
                backend.unmap(backend.context, pool->mapping, pool->size);
                mapped_bytes += size_t(size) - pool->size;
                pool->mapping = mapping;
                pool->size = size_t(size);
                return true;
            }
            uint32_t child = reader.word();
            int32_t offset = int32_t(reader.word()), width = int32_t(reader.word());
            int32_t height = int32_t(reader.word()), stride = int32_t(reader.word());
            uint32_t format = reader.word();
            if (opcode || !reader.done() || offset < 0 || width <= 0 || height <= 0 ||
                width > 8192 || height > 8192 || stride < int64_t(width) * 4 || format > 1 ||
                uint64_t(offset) + uint64_t(height) * uint32_t(stride) > pool->size) return malformed();
            Object *created = add(child, BufferObject);
            if (!created) return false;
            auto *buffer = static_cast<Buffer *>(calloc(1, sizeof(Buffer)));
            if (!buffer) return reject(id, 2, "buffer allocation failed");
            *buffer = {
                1,  child, uint32_t(offset), uint32_t(width), uint32_t(height), uint32_t(stride), format, pool, nullptr,
                {}, false};
            ++pool->references;
            created->data = buffer;
            return true;
        }
        case BufferObject:
            if (!opcode && reader.done())
            {
                auto *buffer = static_cast<Buffer *>(object->data);
                buffer->id = 0;
                release(buffer);
                return deleted(id);
            }
            return malformed();
        case Region:
            if (!opcode && reader.done())
            {
                free(object->data);
                return deleted(id);
            }
            if (opcode == 1 || opcode == 2)
            {
                auto   *region = static_cast<InputRegion *>(object->data);
                int32_t x = int32_t(reader.word()), y = int32_t(reader.word());
                int32_t width = int32_t(reader.word()), height = int32_t(reader.word());
                if (!reader.done() || width < 0 || height < 0) return malformed();
                if (!width || !height) return true;
                if (region->count == 64) return reject(id, 2, "input region complexity limit");
                region->rects[region->count++] = {x, y, width, height, opcode == 1};
                return true;
            }
            return malformed();
        case SurfaceObject:
        {
            auto *state = static_cast<Surface *>(object->data);
            if (!opcode && reader.done())
            {
                if (state->xdg || state->subsurface) return reject(id, 0, "surface still has a role object");
                if (!clear_focus(id)) return false;
                if (!retire_constraints(id)) return false;
                backend.hide(backend.context, id);
                if (!discard_feedback(0, id)) return false;
                release(state->pending); release(state->current);
                state->pending = state->current = nullptr;
                clear_pixels(state);
                if (!discard_callbacks(state)) return false;
                discard_cache(state);
                for (uint32_t child = 2; child < object_limit; ++child)
                {
                    Object *candidate = this->object(child);
                    if (candidate && candidate->kind == ViewportObject && candidate->parent == id)
                        candidate->parent = 0;
                    Surface *sub = surface(child);
                    if (!sub) continue;
                    if (sub->parent == id)
                    {
                        if (!clear_focus(child)) return false;
                        sub->parent  = 0;
                        sub->entered = false;
                    }
                    if (sub->popup_parent == id)
                    {
                        if (!dismiss_popup(child)) return false;
                        sub->popup_parent = 0;
                    }
                }
                free(state->layout.items);
                free(state->pending_layout.items);
                free(state);
                return deleted(id);
            }
            if (opcode == 1)
            {
                uint32_t child = reader.word();
                int32_t x = int32_t(reader.word()), y = int32_t(reader.word());
                Object *source = child ? lookup(child, BufferObject) : nullptr;
                if (!reader.done() || (child && !source) || x || y) return malformed();
                if (source && state->decoration && !state->decoration_configured)
                    return reject(state->decoration, 0, "buffer attached before decoration configure");
                Buffer *buffer = source ? static_cast<Buffer *>(source->data) : nullptr;
                if (buffer) ++buffer->references;
                release(state->pending);
                state->pending = buffer;
                state->attached = true;
                return true;
            }
            if (opcode == 2 || (opcode == 9 && object->version >= 4))
            {
                if (state->decoration && !state->decoration_configured)
                    return reject(state->decoration, 0, "buffer damaged before decoration configure");
                reader.word(); reader.word(); reader.word(); reader.word();
                return reader.done() || malformed();
            }
            if (opcode == 3)
            {
                uint32_t child = reader.word();
                if (!reader.done() || state->callback_count == 32) return malformed();
                if (!add(child, Callback)) return false;
                state->callbacks[state->callback_count++] = child;
                return true;
            }
            if (opcode == 4 || opcode == 5)
            {
                uint32_t region = reader.word();
                if (!reader.done() || (region && !lookup(region, Region))) return malformed();
                if (opcode == 5)
                {
                    state->pending_input_limited = region != 0;
                    state->pending_input = region ? *static_cast<InputRegion *>(objects[region]->data) : InputRegion{};
                }
                return true;
            }
            if (opcode == 6 && reader.done()) return commit(id, state);
            if (opcode == 7 && object->version >= 2)
                return (reader.word() == 0 && reader.done()) || malformed();
            if (opcode == 8 && object->version >= 3)
            {
                int32_t scale = int32_t(reader.word());
                if (!reader.done() || scale <= 0 || scale > 8) return malformed();
                state->pending_scale = uint32_t(scale);
                return true;
            }
            return malformed();
        }
        case Shell:
        {
            if (!opcode && reader.done())
            {
                for (uint32_t child = 2; child < object_limit; ++child)
                    if (lookup(child, XdgSurface) && objects[child]->factory == id)
                        return reject(id, 1, "shell still owns surfaces");
                return deleted(id);
            }
            if (opcode == 1)
            {
                uint32_t child = reader.word();
                if (!reader.done()) return malformed();
                Object *created = add(child, PositionerObject, object->version);
                if (!created) return false;
                created->data = calloc(1, sizeof(Positioner));
                return created->data || reject(id, 2, "positioner allocation failed");
            }
            if (opcode == 2)
            {
                uint32_t child = reader.word(), target = reader.word();
                Surface *state = surface(target);
                if (!reader.done() || !state || state->xdg || state->current || state->cursor || state->x11 ||
                    state->sub_role)
                    return reject(id, 0, "surface already has a role or buffer");
                Object *created = add(child, XdgSurface, 1, target);
                if (!created) return false;
                created->factory = id;
                state->xdg = child;
                return true;
            }
            if (opcode == 3) { reader.word(); return reader.done() || malformed(); }
            return malformed();
        }
        case PositionerObject: {
            auto *positioner = static_cast<Positioner *>(object->data);
            if (!opcode && reader.done())
            {
                free(positioner);
                return deleted(id);
            }
            if (opcode == 1)
            {
                int32_t width = int32_t(reader.word()), height = int32_t(reader.word());
                if (!reader.done() || width <= 0 || height <= 0) return reject(id, 0, "invalid positioner size");
                positioner->width  = width;
                positioner->height = height;
                return true;
            }
            if (opcode == 2)
            {
                int32_t x = int32_t(reader.word()), y = int32_t(reader.word());
                int32_t width = int32_t(reader.word()), height = int32_t(reader.word());
                if (!reader.done() || width <= 0 || height <= 0) return reject(id, 0, "invalid anchor rectangle");
                positioner->x             = x;
                positioner->y             = y;
                positioner->anchor_width  = width;
                positioner->anchor_height = height;
                return true;
            }
            if (opcode >= 3 && opcode <= 5)
            {
                uint32_t value = reader.word();
                if (!reader.done() || (opcode == 5 ? (value & ~63U) != 0 : value > 8))
                    return reject(id, 0, "invalid positioner enum");
                if (opcode == 3) positioner->anchor = value;
                if (opcode == 4) positioner->gravity = value;
                if (opcode == 5) positioner->adjustment = value;
                return true;
            }
            if (opcode == 6)
            {
                int32_t x = int32_t(reader.word()), y = int32_t(reader.word());
                if (!reader.done()) return malformed();
                positioner->offset_x = x;
                positioner->offset_y = y;
                return true;
            }
            return malformed(); // Only v1 is advertised; v3 reactive/reposition is not accepted.
        }
        case XdgSurface:
        {
            Surface *state = surface(object->parent);
            if (!state) return malformed();
            if (!opcode && reader.done())
            {
                if (state->role) return reject(id, 6, "xdg role is still alive");
                state->xdg = 0;
                return deleted(id);
            }
            if (opcode == 1)
            {
                uint32_t child = reader.word();
                if (!reader.done() || state->role || state->popup_role) return malformed();
                if (!add(child, Toplevel, 1, object->parent)) return false;
                state->role = child;
                state->toplevel_role = true;
                return true;
            }
            if (opcode == 2)
            {
                uint32_t child = reader.word(), parent_id = reader.word(), positioner_id = reader.word();
                Object  *parent_object = lookup(parent_id, XdgSurface),
                       *positioner     = lookup(positioner_id, PositionerObject);
                Surface *parent        = parent_object ? surface(parent_object->parent) : nullptr;
                if (!reader.done() || state->role || state->toplevel_role || !parent || !parent->role ||
                    parent == state || !positioner)
                    return reject(object->factory, 3, "invalid popup parent or positioner");
                uint32_t ancestor = parent_object->parent;
                unsigned depth    = 0;
                for (; ancestor && depth < tree_depth_limit; ++depth)
                {
                    if (ancestor == object->parent) return reject(object->factory, 3, "popup parent cycle");
                    Surface *candidate = surface(ancestor);
                    ancestor           = candidate ? candidate->popup_parent : 0;
                }
                if (depth + branch_height(object->parent) > tree_depth_limit)
                    return reject(object->factory, 3, "popup depth limit");
                if (!position_popup(object->factory, state, *static_cast<Positioner *>(positioner->data), parent))
                    return false;
                if (!add(child, Popup, object->version, object->parent)) return false;
                state->popup_role   = true;
                state->popup_parent = parent_object->parent;
                state->popup_order  = ++popup_order;
                state->role         = child;
                state->dismissed    = false;
                return true;
            }
            if (opcode == 3)
            {
                int32_t x = int32_t(reader.word()), y = int32_t(reader.word());
                int32_t width = int32_t(reader.word()), height = int32_t(reader.word());
                if (!reader.done() || width <= 0 || height <= 0) return malformed();
                state->pending_x = x; state->pending_y = y;
                state->pending_width = width; state->pending_height = height;
                return true;
            }
            if (opcode == 4)
            {
                uint32_t ack = reader.word();
                unsigned index = 0;
                while (index < state->configure_count && state->configures[index].serial != ack) ++index;
                if (!reader.done() || !state->configured || index == state->configure_count)
                    return reject(id, 4, "invalid configure serial");
                state->acknowledged_decoration = state->configures[index++].decoration;
                state->configure_count -= index;
                memmove(state->configures, state->configures + index, state->configure_count * sizeof(Configure));
                state->acknowledged = true;
                return true;
            }
            return malformed();
        }
        case Toplevel:
        {
            Surface *state = surface(object->parent);
            if (!state) return malformed();
            if (!opcode && reader.done())
            {
                if (state->decoration) return reject(state->decoration, 2, "decoration still owns the toplevel");
                for (uint32_t child = 2; child < object_limit; ++child)
                {
                    Surface *popup = surface(child);
                    if (popup && popup->popup_parent == object->parent && !dismiss_popup(child)) return false;
                }
                if (!clear_focus(object->parent)) return false;
                backend.hide(backend.context, object->parent);
                state->role = 0;
                return deleted(id);
            }
            if (opcode == 2 || opcode == 3)
            {
                const char *text = reader.string();
                if (!reader.done()) return malformed();
                if (opcode == 2)
                {
                    size_t length = strlen(text);
                    if (length >= sizeof(state->title)) length = sizeof(state->title) - 1;
                    memcpy(state->title, text, length);
                    state->title[length] = 0;
                    backend.title(backend.context, object->parent, state->title);
                }
                return true;
            }
            if (opcode == 1)
            {
                uint32_t parent = reader.word();
                return (reader.done() && (!parent || lookup(parent, Toplevel))) || malformed();
            }
            if (opcode == 7 || opcode == 8)
            {
                int32_t width = int32_t(reader.word()), height = int32_t(reader.word());
                return (reader.done() && width >= 0 && height >= 0) || malformed();
            }
            if (opcode == 4) // A compositor may decline to show its window menu.
            {
                uint32_t seat = reader.word();
                reader.word(); reader.word(); reader.word();
                return (reader.done() && lookup(seat, Seat)) || malformed();
            }
            if (opcode == 5 || opcode == 6)
            {
                uint32_t seat = reader.word(), serial = reader.word();
                uint32_t edges = opcode == 6 ? reader.word() : 0;
                if (!reader.done() || !lookup(seat, Seat)) return malformed();
                if (opcode == 6 && edges != 0 && edges != 1 && edges != 2 && edges != 4 &&
                    edges != 5 && edges != 6 && edges != 8 && edges != 9 && edges != 10)
                    return reject(id, 0, "invalid resize edge");
                // Accept only a live left-button press delivered to this surface.
                // Native code rechecks gesture ownership after this round trip.
                if (!serial || root(pointer_press_surface) != object->parent || serial != pointer_press_serial ||
                    !state->current || state->maximized || (opcode == 6 && !edges))
                    return true;
                pointer_press_surface = pointer_press_serial = 0;
                WindowState actual = {};
                if (!backend.window_action || !backend.window_action(backend.context, object->parent,
                        opcode == 5 ? Move : Resize, edges, actual)) return true;
                if (!pointer_focus(0, 0, 0, backend.milliseconds(backend.context))) return false;
                if (opcode == 6)
                {
                    state->maximized = actual.maximized;
                    state->resizing = actual.resizing;
                    return configure(object->parent, state, actual.width, actual.height);
                }
                return true;
            }
            if ((opcode == 9 || opcode == 10 || opcode == 13) && reader.done())
            {
                WindowState actual = {};
                WindowAction action = opcode == 9 ? Maximize : opcode == 10 ? Restore : Minimize;
                bool accepted = backend.window_action &&
                    backend.window_action(backend.context, object->parent, action, 0, actual);
                if (accepted)
                {
                    state->maximized = actual.maximized;
                    state->resizing = actual.resizing;
                }
                // Minimize has no xdg-shell state/event; focus follows native input.
                if (opcode == 13) return true;
                return configure(object->parent, state, accepted ? actual.width : 0, accepted ? actual.height : 0);
            }
            // Fullscreen can still be declined; report actual unchanged state.
            if (opcode == 11) { uint32_t output_id = reader.word(); if (output_id && !lookup(output_id, Output)) return malformed(); }
            if ((opcode == 11 || opcode == 12) && reader.done()) return configure(object->parent, state);
            return malformed();
        }
        case Popup: {
            Surface *state = surface(object->parent);
            if (!state) return malformed();
            if (!opcode && reader.done())
            {
                uint32_t target = root(object->parent);
                for (uint32_t child = 2; child < object_limit; ++child)
                {
                    Surface *popup = surface(child);
                    if (target && popup && popup->popup_role && popup->role && root(child) == target &&
                        popup->popup_order > state->popup_order)
                        return reject(objects[state->xdg]->factory, 2, "popup is not topmost");
                }
                bool focused = keyboard_surface == object->parent;
                if (!clear_focus(object->parent)) return false;
                state->role         = 0;
                state->dismissed    = true;
                state->grabbed      = false;
                state->popup_parent = 0;
                if (!deleted(id) || (target && !present_tree(target))) return false;
                uint32_t previous = top_grab(target);
                return !focused || keyboard_focus(previous ? previous : target);
            }
            if (opcode == 1)
            {
                uint32_t seat = reader.word(), serial = reader.word();
                Surface *parent = surface(state->popup_parent);
                if (!reader.done() || !lookup(seat, Seat)) return malformed();
                if (state->current || state->grabbed) return reject(id, 0, "popup grab after mapping or repeated grab");
                if (parent && parent->popup_role && !parent->grabbed && !parent->dismissed)
                    return reject(objects[state->xdg]->factory, 3, "popup parent has no grab");
                if (!parent || parent->dismissed || !serial ||
                    (serial != pointer_press_serial && serial != keyboard_press_serial) ||
                    (serial == pointer_press_serial && root(pointer_press_surface) != root(object->parent)) ||
                    (serial == keyboard_press_serial && root(keyboard_surface) != root(object->parent)))
                    return dismiss_popup(object->parent);
                uint32_t previous = top_grab(root(object->parent));
                if (previous && previous != state->popup_parent)
                    return reject(objects[state->xdg]->factory, 2, "grabbing popup parent is not topmost");
                state->grabbed = true;
                return true;
            }
            return malformed();
        }
        case Seat:
            if (opcode == 0 || opcode == 1)
            {
                uint32_t child = reader.word();
                Kind kind = opcode ? KeyboardObject : PointerObject;
                if (!reader.done() || !add(child, kind, object->version, id)) return malformed();
                if (opcode)
                {
                    if (!Event(child, 0).word(1).word(backend.keymap_size).send_fd(backend, backend.keymap_fd))
                        return false;
                    Object *keyboard = objects[child];
                    if (keyboard->version >= 4 && !Event(child, 5).word(25).word(600).send(backend)) return false;
                    if (keyboard_surface &&
                        (!Event(child, 1).word(next_serial()).word(keyboard_surface).array(nullptr, 0).send(backend) ||
                         !Event(child, 4).word(next_serial()).word(modifiers_depressed).word(modifiers_latched)
                             .word(modifiers_locked).word(modifiers_group).send(backend))) return false;
                }
                else if (pointer_surface)
                {
                    Object *pointer = objects[child];
                    pointer->pointer_enter_serial = next_serial();
                    if (!Event(child, 0).word(pointer->pointer_enter_serial).word(pointer_surface)
                            .word(uint32_t(pointer_x)).word(uint32_t(pointer_y)).send(backend)) return false;
                    if (active_lock && pointer->version >= 5 && !Event(child, 5).send(backend)) return false;
                }
                return true;
            }
            if (opcode == 3 && object->version >= 5 && reader.done()) return deleted(id);
            return malformed();
        case PointerObject:
            if (opcode == 0)
            {
                uint32_t serial = reader.word();
                uint32_t target = reader.word();
                reader.word(); reader.word();
                Surface *cursor = target ? surface(target) : nullptr;
                if (!reader.done() || (target && !cursor)) return malformed();
                if (!pointer_surface || !serial || serial != object->pointer_enter_serial) return true;
                if (cursor)
                {
                    if (cursor->xdg || cursor->role || cursor->x11 || cursor->sub_role || cursor->popup_role)
                        return reject(id, 0, "cursor surface already has another role");
                    cursor->cursor = true;
                }
                return true;
            }
            if (opcode == 1 && object->version >= 3 && reader.done()) return deleted(id);
            return malformed();
        case KeyboardObject:
            if (opcode == 0 && object->version >= 3 && reader.done()) return deleted(id);
            return malformed();
        case Output: // v2 has no requests.
        case Callback:
        case PresentationFeedbackObject: // Events are terminal; this object has no requests.
            return malformed();
        }
        return malformed();
    }
};

Session *create(const Backend &backend)
{
    if (!backend.emit || !backend.map || !backend.unmap || !backend.close_fd || !backend.present ||
        !backend.hide || !backend.title || !backend.milliseconds || !backend.output_width || !backend.output_height)
        return nullptr;
    auto *session = static_cast<Session *>(calloc(1, sizeof(Session)));
    if (!session) return nullptr;
    session->backend = backend;
    auto *display = static_cast<Object *>(calloc(1, sizeof(Object)));
    if (!display) { free(session); return nullptr; }
    display->kind = Display;
    display->version = 1;
    session->objects[1] = display;
    session->error = "";
    return session;
}

bool enable_presentation(Session *session, const PresentationBackend &backend)
{
    if (!session || session->failed || session->request.object || session->length || session->descriptor_count ||
        !backend.present || !backend.poll || !backend.cancel) return false;
    session->presentation = backend;
    return true;
}

bool poll_presentation(Session *session)
{
    return session && !session->failed && session->poll_feedback();
}

bool enable_server_decorations(Session *session)
{
    if (!session || session->failed || session->request.object || session->length || session->descriptor_count)
        return false;
    session->server_decorations = true;
    return true;
}

bool enable_render_node(Session *session, const char *path)
{
    constexpr const char prefix[] = "/dev/dri/renderD";
    if (!session || session->failed || session->request.object || session->length || session->descriptor_count ||
        !session->dmabuf_available() ||
        !path || strncmp(path, prefix, sizeof(prefix) - 1)) return false;
    size_t length = strlen(path);
    if (length <= sizeof(prefix) - 1 || length >= sizeof(session->render_node)) return false;
    for (size_t i = sizeof(prefix) - 1; i < length; ++i)
        if (path[i] < '0' || path[i] > '9') return false;
    memcpy(session->render_node, path, length + 1);
    return true;
}

bool enable_dmabuf_feedback(Session *session, uint64_t device, int (*create_table)(void *, const void *, size_t))
{
    if (!session || session->failed || session->request.object || session->length || session->descriptor_count ||
        !session->dmabuf_available() || !session->backend.emit_fd || !device || !create_table) return false;
    session->dmabuf_device = device;
    session->create_dmabuf_table = create_table;
    return true;
}

bool enable_relative_pointer(Session *session)
{
    if (!session || session->failed || session->request.object || session->length || session->descriptor_count ||
        !session->seat_available()) return false;
    session->relative_pointer_enabled = true;
    return true;
}

bool enable_pointer_constraints(Session *session, const PointerLockBackend &backend)
{
    if (!session || session->failed || session->request.object || session->length || session->descriptor_count ||
        !session->relative_pointer_enabled || !session->seat_available() || !backend.lock || !backend.unlock)
        return false;
    session->pointer_lock = backend;
    return true;
}

bool enable_text_input(Session *session, const TextInputBackend &backend)
{
    if (!session || session->failed || session->request.object || session->length || session->descriptor_count ||
        !session->seat_available() || !backend.update) return false;
    session->text_input = backend;
    return true;
}

bool commit_text(Session *session, uint32_t surface, const char *utf8)
{
    if (!session || session->failed || !utf8 || !*utf8 || !ime_utf8_valid(utf8, 1024)) return false;
    const uint32_t id = session->active_text_input;
    if (!id || surface != session->keyboard_surface || session->text_password) return true;
    const auto *input = static_cast<TextInput *>(session->objects[id]->data);
    return Event(id, 3).string(utf8).send(session->backend) &&
           Event(id, 5).word(input->commits).send(session->backend);
}

void destroy(Session *session)
{
    if (!session) return;
    session->destroying = true;
    for (uint32_t id = 2; id < object_limit; ++id)
        if (session->lookup(id, PresentationFeedbackObject)) session->finish_feedback(id, nullptr);
    while (session->presentation_groups)
    {
        auto *group = session->presentation_groups;
        session->presentation_groups = group->next;
        if (group->ticket) session->presentation.cancel(session->backend.context, group->ticket);
        free(group);
    }
    session->deactivate_text_input();
    if (session->active_lock)
        session->unlock_constraint(session->active_lock, session->object(session->active_lock), false);
    // Surface refs can outlive protocol buffer/pool objects. Retire this layer
    // first, then buffer objects, then pool objects; each owns an independent ref.
    for (uint32_t id = 2; id < object_limit; ++id)
    {
        Object *object = session->lookup(id, SurfaceObject);
        if (!object || !object->data) continue;
        auto *state = static_cast<Surface *>(object->data);
        session->backend.hide(session->backend.context, id);
        session->release(state->pending); session->release(state->current);
        session->clear_pixels(state);
        session->discard_cache(state);
        free(state->layout.items);
        free(state->pending_layout.items);
        free(state);
        object->data = nullptr;
    }
    for (uint32_t id = 2; id < object_limit; ++id)
    {
        Object *object = session->lookup(id, BufferObject);
        if (object) session->release(static_cast<Buffer *>(object->data));
    }
    for (uint32_t id = 1; id < object_limit; ++id)
    {
        Object *object = session->objects[id];
        if (object && object->kind == DmabufParams) session->release_parameters(static_cast<Parameters *>(object->data));
        if (object && object->kind == PoolObject) session->release(static_cast<Pool *>(object->data));
        if (object && object->kind == DataSourceObject) session->release(static_cast<DataSource *>(object->data));
        if (object && (object->kind == LockedPointer || object->kind == ConfinedPointer ||
                       object->kind == TextInputObject))
            free(object->data);
        if (object && (object->kind == PositionerObject || object->kind == Region)) free(object->data);
        free(object);
    }
    for (auto *offer : session->offers)
    {
        if (offer && offer->kind == DataOffer) session->release(static_cast<DataSource *>(offer->data));
        if (offer && offer->kind == BufferObject) session->release(static_cast<Buffer *>(offer->data));
        free(offer);
    }
    session->release(session->selection);
    for (size_t index = 0; index < session->descriptor_count; ++index)
        session->backend.close_fd(session->backend.context, session->descriptors[index]);
    free(session);
}

FeedResult feed_budgeted(Session *session, const void *bytes, size_t length,
                         const int *fds, size_t count, unsigned request_limit)
{
    if (!session) return FeedResult::Failed;
    if (!request_limit || session->failed || count > fd_limit - session->descriptor_count ||
        length > wire_limit - session->length ||
        (length && !bytes) || (count && !fds))
    {
        if (fds) for (size_t index = 0; index < count; ++index) session->backend.close_fd(session->backend.context, fds[index]);
        session->reject(1, 1, "input queue limit or invalid transport data");
        return FeedResult::Failed;
    }
    if (length) memcpy(session->wire + session->length, bytes, length);
    session->length += length;
    if (count) memcpy(session->descriptors + session->descriptor_count, fds, count * sizeof(int));
    session->descriptor_count += count;
    unsigned dispatched = 0;
    while (session->length >= 8 && dispatched < request_limit)
    {
        uint32_t id, header;
        memcpy(&id, session->wire, 4);
        memcpy(&header, session->wire + 4, 4);
        unsigned opcode = header & 0xffff, size = header >> 16;
        Object *object = session->object(id);
        if (size < 8 || (size & 3) || !object)
        {
            session->request = {object ? interfaces[object->kind] : "unknown", id, opcode, size, 0, {}};
            session->reject(id, 0, "invalid wire header or object");
            return FeedResult::Failed;
        }
        if (size > session->length) break;
        if (((object->kind == Shm && !opcode) || (object->kind == DataOffer && opcode == 1) ||
             (object->kind == DmabufParams && opcode == 1) ||
             (object->kind == Drm && object->version >= 2 && opcode == 3)) &&
            !session->descriptor_count) break;
        Reader reader(session->wire + 8, size - 8);
        session->request = {interfaces[object->kind], id, opcode, size, (size - 8) / 4, {}};
        // The diagnostic prefix must not expose the editor's surrounding text.
        if (object->kind == TextInputObject && opcode == 3) session->request.argument_count = 0;
        if (session->request.argument_count > 4) session->request.argument_count = 4;
        memcpy(session->request.arguments, session->wire + 8, session->request.argument_count * sizeof(uint32_t));
        if (!session->dispatch(id, opcode, reader))
        {
            if (!session->failed) session->reject(id, 3, "event transport failed");
            return FeedResult::Failed;
        }
        session->length -= size;
        memmove(session->wire, session->wire + size, session->length);
        if (session->text_input.update) memset(session->wire + session->length, 0, size);
        ++dispatched;
    }
    return dispatched == request_limit && session->length >= 8 ? FeedResult::Buffered : FeedResult::NeedsInput;
}

bool feed(Session *session, const void *bytes, size_t length, const int *fds, size_t count)
{
    return feed_budgeted(session, bytes, length, fds, count, ~0U) != FeedResult::Failed;
}

bool resize(Session *session, uint32_t surface, uint32_t width, uint32_t height, bool maximized, bool resizing)
{
    Surface *state = session && !session->failed ? session->surface(surface) : nullptr;
    if (!state || !width || !height || width > 8192 || height > 8192) return false;
    state->maximized = maximized;
    state->resizing = resizing;
    return session->configure(surface, state, width, height);
}

bool request_close(Session *session, uint32_t surface)
{
    Surface *state = session && !session->failed ? session->surface(surface) : nullptr;
    return state && state->role && Event(state->role, 1).send(session->backend);
}

bool x11_window(Session *session, uint32_t surface, const char *title, bool mapped, bool decorated)
{
    Surface *state = session && !session->failed ? session->surface(surface) : nullptr;
    if (!state || state->xdg || state->role || state->cursor || state->sub_role || state->popup_role || !title ||
        strlen(title) >= sizeof(state->title))
        return false;
    bool changed = !state->x11 || state->x11_mapped != mapped || state->x11_decorated != decorated ||
                   strcmp(state->title, title);
    state->x11 = true;
    state->x11_mapped = mapped;
    state->x11_decorated = decorated;
    strcpy(state->title, title);
    if (!changed) return true;
    session->backend.title(session->backend.context, surface, title);
    if (!mapped)
    {
        if (!session->clear_focus(surface)) return false;
        session->backend.hide(session->backend.context, surface);
        state->entered = false;
        return true;
    }
    // X11 and Wayland arrive independently. Present a committed snapshot even
    // when the XWM association arrived after the first wl_surface.commit.
    return !state->current || state->attached || session->present_tree(surface);
}

bool keyboard_focus(Session *session, uint32_t surface)
{
    if (!session || session->failed || !session->seat_available()) return false;
    Surface *state = session->surface(surface);
    if (state && state->sub_role) return false;
    uint32_t grab = session->top_grab(0);
    if (grab && (!surface || session->root(grab) != surface))
    {
        uint32_t target = session->root(grab);
        while ((grab = session->top_grab(target)))
            if (!session->dismiss_popup(grab)) return false;
        if (target && !session->present_tree(target)) return false;
    }
    grab = surface ? session->top_grab(surface) : 0;
    return session->keyboard_focus(grab ? grab : surface);
}

bool keyboard_key(Session *session, uint32_t surface, uint32_t key, bool pressed, uint32_t time)
{
    if (!session || session->failed || !session->seat_available() || !session->surface(surface) || !key || key > 767)
        return false;
    if (!session->keyboard_surface || session->root(session->keyboard_surface) != surface) return false;
    uint32_t serial                = session->next_serial();
    session->keyboard_press_serial = pressed ? serial : 0;
    for (uint32_t id = 2; id < object_limit; ++id)
        if (session->lookup(id, KeyboardObject) &&
            !Event(id, 3).word(serial).word(time).word(key).word(pressed ? 1 : 0).send(session->backend))
            return false;
    return true;
}

bool keyboard_modifiers(Session *session, uint32_t surface, uint32_t depressed, uint32_t latched,
                        uint32_t locked, uint32_t group)
{
    if (!session || session->failed || !session->seat_available() || !session->surface(surface) ||
        !session->keyboard_surface || session->root(session->keyboard_surface) != surface)
        return false;
    session->modifiers_depressed = depressed;
    session->modifiers_latched = latched;
    session->modifiers_locked = locked;
    session->modifiers_group = group;
    for (uint32_t id = 2; id < object_limit; ++id)
        if (session->lookup(id, KeyboardObject) &&
            !Event(id, 4).word(session->next_serial()).word(depressed).word(latched).word(locked).word(group)
                .send(session->backend)) return false;
    return true;
}

bool pointer_motion(Session *session, uint32_t surface, int32_t x, int32_t y, uint32_t time)
{
    if (!session || session->failed || !session->seat_available()) return false;
    int64_t  local_x = x, local_y = y;
    uint32_t target = surface ? session->hit_test(surface, local_x, local_y) : 0;
    if (surface && session->pointer_buttons && session->pointer_grab_surface)
    {
        int64_t offset_x = 0, offset_y = 0;
        if (session->surface_offset(session->pointer_grab_surface, surface, offset_x, offset_y))
        {
            target  = session->pointer_grab_surface;
            local_x = int64_t(x) - offset_x * 256;
            local_y = int64_t(y) - offset_y * 256;
        }
    }
    if (!surface)
    {
        uint32_t grab = 0, owner = 0;
        while ((grab = session->top_grab(0)))
        {
            owner = session->root(grab);
            if (!session->dismiss_popup(grab)) return false;
        }
        if (owner && (!session->present_tree(owner) || !session->keyboard_focus(owner))) return false;
    }
    if (local_x < -2147483647LL - 1 || local_x > 2147483647LL || local_y < -2147483647LL - 1 || local_y > 2147483647LL)
        return false;
    return session->pointer_focus(target, int32_t(local_x), int32_t(local_y), time);
}

bool pointer_relative_motion(Session *session, uint32_t surface, uint64_t time_us,
                             int32_t dx, int32_t dy, int32_t dx_unaccelerated, int32_t dy_unaccelerated)
{
    if (!session || session->failed || !session->relative_pointer_enabled || !session->seat_available() || !surface)
        return false;
    if (!session->pointer_surface || session->root(session->pointer_surface) != surface) return true;
    bool emitted = false;
    for (uint32_t id = 2; id < object_limit; ++id)
    {
        if (!session->lookup(id, RelativePointer)) continue;
        if (!Event(id, 0).word(uint32_t(time_us >> 32)).word(uint32_t(time_us))
                .word(uint32_t(dx)).word(uint32_t(dy))
                .word(uint32_t(dx_unaccelerated)).word(uint32_t(dy_unaccelerated)).send(session->backend)) return false;
        emitted = true;
    }
    // Pinned Xwayland accumulates relative motion until wl_pointer.frame for
    // seat v5. Locked pointers have no absolute motion to finish that group.
    if (emitted)
        for (uint32_t id = 2; id < object_limit; ++id)
        {
            Object *pointer = session->lookup(id, PointerObject);
            if (pointer && pointer->version >= 5 && !Event(id, 5).send(session->backend)) return false;
        }
    return true;
}

bool pointer_button(Session *session, uint32_t surface, uint32_t button, bool pressed, uint32_t time)
{
    if (!session || session->failed || !session->seat_available() || !surface || button < 0x110 || button > 0x11f)
        return false;
    if (!session->pointer_surface || session->root(session->pointer_surface) != surface) return true;
    uint32_t serial = session->next_serial();
    uint32_t grab   = session->top_grab(surface);
    if (pressed && grab && !session->descendant(session->pointer_surface, grab))
    {
        while ((grab = session->top_grab(surface)))
            if (!session->dismiss_popup(grab)) return false;
        return session->present_tree(surface) && session->keyboard_focus(surface);
    }
    uint32_t mask = 1U << (button - 0x110);
    if (pressed)
    {
        if (!session->pointer_buttons) session->pointer_grab_surface = session->pointer_surface;
        session->pointer_buttons |= mask;
    }
    else
    {
        session->pointer_buttons &= ~mask;
        if (!session->pointer_buttons) session->pointer_grab_surface = 0;
    }
    if (button == 0x110)
    {
        session->pointer_press_surface = pressed ? session->pointer_surface : 0;
        session->pointer_press_serial = pressed ? serial : 0;
    }
    for (uint32_t id = 2; id < object_limit; ++id)
    {
        Object *pointer = session->lookup(id, PointerObject);
        if (!pointer) continue;
        if (!Event(id, 3).word(serial).word(time).word(button).word(pressed ? 1 : 0)
                .send(session->backend)) return false;
        if (pointer->version >= 5 && !Event(id, 5).send(session->backend)) return false;
    }
    return true;
}

bool pointer_axis(Session *session, uint32_t surface, uint32_t axis, int32_t value, uint32_t time)
{
    if (!session || session->failed || !session->seat_available() || !surface || axis > 1) return false;
    if (!session->pointer_surface || session->root(session->pointer_surface) != surface) return true;
    for (uint32_t id = 2; id < object_limit; ++id)
    {
        Object *pointer = session->lookup(id, PointerObject);
        if (!pointer) continue;
        if (!Event(id, 4).word(time).word(axis).word(uint32_t(value)).send(session->backend)) return false;
        if (pointer->version >= 5 && !Event(id, 5).send(session->backend)) return false;
    }
    return true;
}

const char *last_error(const Session *session) { return session ? session->error : "session allocation failed"; }

RequestInfo last_request(const Session *session) { return session ? session->request : RequestInfo{}; }
} // namespace xjwayland
