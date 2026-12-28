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
            RelativeManager, RelativePointer, ConstraintsManager, LockedPointer, ConfinedPointer, DmabufFeedback,
            DecorationManager, ToplevelDecoration, TextInputManager, TextInputObject };
constexpr const char *interfaces[] = {
    "wl_display", "wl_registry", "wl_callback", "wl_compositor", "wl_shm", "wl_shm_pool", "wl_buffer",
    "wl_surface", "wl_region", "xdg_wm_base", "xdg_surface", "xdg_toplevel", "wl_output", "wl_seat",
    "wl_pointer", "wl_keyboard", "wl_data_device_manager", "wl_data_source", "wl_data_device", "wl_data_offer",
    "zwp_linux_dmabuf_v1", "zwp_linux_buffer_params_v1", "wl_drm",
    "zwp_relative_pointer_manager_v1", "zwp_relative_pointer_v1", "zwp_pointer_constraints_v1",
    "zwp_locked_pointer_v1", "zwp_confined_pointer_v1", "zwp_linux_dmabuf_feedback_v1",
    "zxdg_decoration_manager_v1", "zxdg_toplevel_decoration_v1",
    "zwp_text_input_manager_v3", "zwp_text_input_v3"
};
static_assert(sizeof(interfaces) / sizeof(interfaces[0]) == TextInputObject + 1, "protocol interface inventory");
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
};
struct Configure
{
    uint32_t serial;
    Decoration decoration;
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
    {1, "wl_compositor", 4, Compositor}, {2, "wl_shm", 1, Shm},
    {3, "xdg_wm_base", 1, Shell}, {4, "wl_output", 2, Output}, {5, "wl_seat", 5, Seat},
    {6, "wl_data_device_manager", 1, DataManager},
    {7, "zwp_linux_dmabuf_v1", dmabuf_feedback_version, DmabufFactory}, {8, "wl_drm", 2, Drm},
    {9, "zwp_relative_pointer_manager_v1", 1, RelativeManager},
    {10, "zwp_pointer_constraints_v1", 1, ConstraintsManager},
    {11, "zxdg_decoration_manager_v1", 1, DecorationManager},
    {12, "zwp_text_input_manager_v3", 1, TextInputManager}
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
        *buffer = {1, child, 0, d.width, d.height, d.width * 4, 0, nullptr, image};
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
               object->parent == pointer_surface && object->parent == keyboard_surface &&
               pointer_x >= 0 && pointer_y >= 0 &&
               int64_t(pointer_x) < int64_t(state->current->width / state->scale) * 256 &&
               int64_t(pointer_y) < int64_t(state->current->height / state->scale) * 256;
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
        // Native window activation is our desktop policy for CSD styling.
        // Keyboard enter/leave alone does not update xdg_toplevel state.
        // Teardown withdraws focus without configuring an unmapped role.
        if (notify_activation)
        {
            uint32_t transition[] = {previous, target};
            for (uint32_t id : transition)
            {
                Surface *state = id ? surface(id) : nullptr;
                if (state && state->configured && state->current && !configure(id, state)) return false;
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
        if (pointer_press_surface == target) pointer_press_surface = pointer_press_serial = 0;
        if (keyboard_surface == target && !keyboard_focus(0, false)) return false;
        if (pointer_surface == target && !pointer_focus(0, 0, 0, backend.milliseconds(backend.context))) return false;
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
        uint32_t states[3] = {};
        unsigned count = 0;
        if (keyboard_surface == id) states[count++] = 4;
        if (state->maximized) states[count++] = 1;
        if (state->resizing) states[count++] = 3;
        if (!Event(state->role, 0).word(width).word(height).array(states, count * sizeof(uint32_t)).send(backend))
            return false;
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
            if (!Event(id, 0).word(global.name).string(global.interface).word(global_version(global)).send(backend))
                return false;
        }
        return true;
    }
    bool commit(uint32_t id, Surface *state)
    {
        state->input_limited = state->pending_input_limited;
        for (uint32_t child = 2; pointer_lock.lock && child < object_limit; ++child)
        {
            Object *object = this->object(child);
            if (!object || (object->kind != LockedPointer && object->kind != ConfinedPointer) ||
                object->parent != id) continue;
            auto *constraint = static_cast<Constraint *>(object->data);
            if (constraint->region_pending)
            {
                constraint->limited = constraint->pending_limited;
                constraint->region_pending = false;
            }
        }
        if (state->role && (!state->configured || (state->decoration && !state->decoration_configured)) &&
            !configure(id, state)) return false;
        bool attached = state->attached;
        if (attached)
        {
            if (state->pending && state->xdg && !state->acknowledged)
                return reject(state->xdg, 3, "buffer committed before configure acknowledgement");
            release(state->current);
            state->current = state->pending;
            state->pending = nullptr;
            state->attached = false;
        }
        state->scale = state->pending_scale;
        state->x = state->pending_x;
        state->y = state->pending_y;
        state->width = state->pending_width;
        state->height = state->pending_height;
        Buffer *buffer = state->current;
        if (buffer && (buffer->width % state->scale || buffer->height % state->scale))
            return reject(id, 2, "buffer dimensions are not divisible by scale");
        // Only a new attach transfers client pixels to this commit. After
        // wl_buffer.release the client may immediately overwrite that memory;
        // geometry/damage-only commits must use our retained copy instead.
        if (attached)
        {
            if (buffer)
            {
                if (!copy_pixels(id, state, buffer)) return false;
            }
            else clear_pixels(state);
        }
        if (buffer && (state->role || (state->x11 && state->x11_mapped)))
        {
            int32_t width = int32_t(buffer->width / state->scale), height = int32_t(buffer->height / state->scale);
            // Window geometry is clipped against the surface bounds before
            // exposing pixels to a backend. No client size reaches allocation
            // or pointer arithmetic without these overflow-safe bounds.
            int32_t left = state->x > 0 ? state->x : 0, top = state->y > 0 ? state->y : 0;
            int64_t right = state->width ? int64_t(state->x) + state->width : width;
            int64_t bottom = state->height ? int64_t(state->y) + state->height : height;
            if (right > width) right = width;
            if (bottom > height) bottom = height;
            if (right <= left || bottom <= top) return reject(state->xdg, 5, "empty window geometry");
            const bool server_frame = state->x11 ? state->x11_decorated :
                state->decoration && state->acknowledged_decoration == ServerSide;
            Frame frame = {state->pixels, buffer->width, buffer->height, buffer->width * 4,
                           buffer->format, state->scale,
                           left, top, int32_t(right - left), int32_t(bottom - top), state->title,
                           server_frame ? ServerSide : ClientSide, state->capture};
            if (!backend.present(backend.context, id, frame)) return reject(id, 2, "native presentation failed");
            if (!state->entered)
            {
                for (uint32_t output_id = 2; output_id < object_limit; ++output_id)
                    if (lookup(output_id, Output) && !Event(id, 0).word(output_id).send(backend)) return false;
                state->entered = true;
            }
        }
        else if (attached && !buffer)
        {
            if (!clear_focus(id)) return false;
            backend.hide(backend.context, id);
            state->configured = state->acknowledged = state->entered = false;
            state->decoration_configured = false;
            state->acknowledged_decoration = ClientSide;
            state->configure_count = 0;
            state->configure_width = state->configure_height = 0;
            state->maximized = state->resizing = false;
        }
        // The CPU snapshot or private GPU copy completed synchronously.
        // Release each newly committed client buffer, including cursor/unmapped
        // surfaces. Metadata refs and owned pixels survive until replacement.
        if (attached && buffer && buffer->id && !Event(buffer->id, 0).send(backend)) return false;
        for (unsigned index = 0; index < state->callback_count; ++index)
        {
            uint32_t callback = state->callbacks[index];
            if (!Event(callback, 0).word(backend.milliseconds(backend.context)).send(backend) || !deleted(callback))
                return false;
        }
        state->callback_count = 0;
        return update_constraints();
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
                if (global.kind == Seat)
                    return Event(child, 0).word(3).send(backend) &&
                           (version < 2 || Event(child, 1).string("XJ380 native seat").send(backend));
                return true;
            }
            return reject(id, 0, "unknown global");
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
            *buffer = {1, child, uint32_t(offset), uint32_t(width), uint32_t(height), uint32_t(stride), format, pool, nullptr};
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
            if (!opcode && reader.done()) return deleted(id);
            if (opcode == 1 || opcode == 2)
            {
                reader.word(); reader.word(); reader.word(); reader.word();
                if (reader.done()) return true; // Full-copy renderer does not use damage/opacity hints.
            }
            return malformed();
        case SurfaceObject:
        {
            auto *state = static_cast<Surface *>(object->data);
            if (!opcode && reader.done())
            {
                if (state->xdg) return reject(id, 0, "surface still has an xdg_surface");
                if (!clear_focus(id)) return false;
                if (!retire_constraints(id)) return false;
                backend.hide(backend.context, id);
                release(state->pending); release(state->current);
                state->pending = state->current = nullptr;
                clear_pixels(state);
                for (unsigned index = 0; index < state->callback_count; ++index)
                    if (!deleted(state->callbacks[index])) return false;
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
                if (opcode == 5) state->pending_input_limited = region != 0;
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
            if (opcode == 2)
            {
                uint32_t child = reader.word(), target = reader.word();
                Surface *state = surface(target);
                if (!reader.done() || !state || state->xdg || state->current || state->cursor || state->x11)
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
                if (!reader.done() || state->role) return malformed();
                if (!add(child, Toplevel, 1, object->parent)) return false;
                state->role = child;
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
                if (!serial || pointer_press_surface != object->parent || serial != pointer_press_serial ||
                    !state->current || state->maximized || (opcode == 6 && !edges)) return true;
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
                    if (cursor->xdg || cursor->role || cursor->x11) return reject(id, 0, "cursor surface already has another role");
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
                       object->kind == TextInputObject)) free(object->data);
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
    if (!state || state->xdg || state->role || state->cursor || !title || strlen(title) >= sizeof(state->title))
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
    return !state->current || state->attached || session->commit(surface, state);
}

bool keyboard_focus(Session *session, uint32_t surface)
{
    return session && !session->failed && session->seat_available() && session->keyboard_focus(surface);
}

bool keyboard_key(Session *session, uint32_t surface, uint32_t key, bool pressed, uint32_t time)
{
    if (!session || session->failed || !session->seat_available() || !session->surface(surface) || !key || key > 767)
        return false;
    if (session->keyboard_surface != surface) return false;
    for (uint32_t id = 2; id < object_limit; ++id)
        if (session->lookup(id, KeyboardObject) &&
            !Event(id, 3).word(session->next_serial()).word(time).word(key).word(pressed ? 1 : 0)
                .send(session->backend)) return false;
    return true;
}

bool keyboard_modifiers(Session *session, uint32_t surface, uint32_t depressed, uint32_t latched,
                        uint32_t locked, uint32_t group)
{
    if (!session || session->failed || !session->seat_available() || !session->surface(surface) ||
        session->keyboard_surface != surface) return false;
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
    return session && !session->failed && session->seat_available() && session->pointer_focus(surface, x, y, time);
}

bool pointer_relative_motion(Session *session, uint32_t surface, uint64_t time_us,
                             int32_t dx, int32_t dy, int32_t dx_unaccelerated, int32_t dy_unaccelerated)
{
    if (!session || session->failed || !session->relative_pointer_enabled || !session->seat_available() ||
        !surface || session->pointer_surface != surface) return false;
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
    if (!session || session->failed || !session->seat_available() || session->pointer_surface != surface ||
        button < 0x110 || button > 0x11f) return false;
    uint32_t serial = session->next_serial();
    if (button == 0x110)
    {
        session->pointer_press_surface = pressed ? surface : 0;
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
    if (!session || session->failed || !session->seat_available() || session->pointer_surface != surface || axis > 1)
        return false;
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
