// SPDX-License-Identifier: Apache-2.0
#include "xwm.h"
#include "../../include/ime_utf8.h"
#include <stdlib.h>
#include <string.h>

namespace xjx11
{
namespace
{
constexpr size_t capacity = 128 * 1024;
constexpr unsigned window_limit = 256, pending_limit = 512;
enum Atom
{
    SurfaceId, WmSelection, Protocols, DeleteWindow, TakeFocus, Name, Utf8Name, Utf8,
    WmState, NetSupported, NetWmCheck, NetActive, NetState, NetMaxH, NetMaxV,
    Hints, ChangeState, NetHidden, NetClose, NetFullscreen, NetClientList, MotifHints, NetMoveResize,
    TransientFor, NetWindowType, NetDialog, TextInput, AtomCount
};
constexpr const char *names[] = {"WL_SURFACE_ID", "WM_S0", "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_TAKE_FOCUS",
    "WM_NAME", "_NET_WM_NAME", "UTF8_STRING", "WM_STATE", "_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK",
    "_NET_ACTIVE_WINDOW", "_NET_WM_STATE", "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_MAXIMIZED_VERT",
    "WM_HINTS", "WM_CHANGE_STATE", "_NET_WM_STATE_HIDDEN", "_NET_CLOSE_WINDOW", "_NET_WM_STATE_FULLSCREEN",
    "_NET_CLIENT_LIST", "_MOTIF_WM_HINTS", "_NET_WM_MOVERESIZE",
    "WM_TRANSIENT_FOR", "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_DIALOG", "_XJ380_IME_V1"};
uint16_t half(const void *p) { uint16_t n; memcpy(&n, p, 2); return n; }
uint32_t word(const void *p) { uint32_t n; memcpy(&n, p, 4); return n; }
void put16(void *p, uint16_t n) { memcpy(p, &n, 2); }
void put32(void *p, uint32_t n) { memcpy(p, &n, 4); }
enum FullscreenRequest { NoFullscreenRequest, ToggleFullscreenRequest, EnterFullscreenRequest, LeaveFullscreenRequest };
enum class Decoration : uint8_t { Pending, Native, Client };
constexpr uint32_t motif_has_decorations = 1U << 1;
constexpr uint32_t motif_decor_all = 1U, motif_decor_parts = 0x7e;
constexpr uint32_t motif_decor_border = 1U << 1, motif_decor_resize_handles = 1U << 2;
struct Window
{
    uint32_t id, surface;
    int16_t x, y;
    bool mapped, override_redirect, delete_window, take_focus, utf8_name, dirty;
    bool protocols_known, hints_known, accepts_input, focus_pending, close_pending;
    bool initial_state_known, maximized, minimized, activate_pending, fullscreen, listed;
    bool type_known, transient_known, dialog, resize_border_only, managed_popup;
    bool root_child, text_reply_available;
    uint32_t transient_for;
    uint32_t activation_time, focus_time;
    uint64_t map_order, parent_map_order;
    unsigned action;
    FullscreenRequest fullscreen_action;
    Decoration decoration;
    char title[256];

    bool decorated() const { return !override_redirect && decoration != Decoration::Client; }
};
enum Reply { Intern, Composite, Property, Barrier };
struct Pending { bool used; uint16_t sequence; Reply kind; uint32_t window, detail; bool refresh; };
}

struct Manager
{
    Backend backend;
    uint8_t input[capacity];
    size_t used;
    uint16_t sequence;
    uint32_t root, owner, atoms[AtomCount];
    unsigned atom_count;
    bool setup, composite_ready, initialized, usable, failed, fullscreen_supported;
    bool client_list_dirty;
    uint32_t active, timestamp;
    TextInputUpdate text_update;
    struct { uint32_t target, reply, surface, control; } text;
    uint64_t next_map_order;
    const char *message;
    Window windows[window_limit];
    Pending replies[pending_limit];

    bool fail(const char *why) { failed = true; message = why; return false; }
    bool request(uint8_t *bytes, size_t length, Reply kind = Barrier, uint32_t window = 0,
                 uint32_t detail = 0, bool reply = false)
    {
        if (failed || length < 4 || length % 4 || length > 65532) return fail("invalid XWM request");
        put16(bytes + 2, uint16_t(length / 4));
        ++sequence;
        if (reply)
        {
            Pending *slot = nullptr;
            for (auto &entry : replies)
            {
                if (entry.used && entry.sequence == sequence) return fail("XWM sequence overflow");
                if (!entry.used && !slot) slot = &entry;
            }
            if (!slot) return fail("too many outstanding XWM replies");
            *slot = {true, sequence, kind, window, detail, false};
        }
        return backend.emit(backend.context, bytes, length) || fail("XWM output unavailable");
    }
    Window *find(uint32_t id, bool add = false)
    {
        for (auto &w : windows) if (w.id == id) return &w;
        if (add && id && id != root && id != owner)
            for (auto &w : windows) if (!w.id)
            { w.id = id; w.accepts_input = true; strcpy(w.title, "X11 application"); return &w; }
        return nullptr;
    }
    Window *surface(uint32_t id)
    {
        for (auto &w : windows) if (w.id && w.surface == id) return &w;
        return nullptr;
    }
    unsigned atom_limit() const { return text_update ? AtomCount : TextInput; }

    bool text_target(const Window &window) const
    {
        return window.id && window.id == active && window.root_child && window.mapped && window.listed &&
               window.surface && !window.minimized && !window.override_redirect && !window.managed_popup &&
               (window.accepts_input || window.take_focus);
    }

    void clear_text_input()
    {
        if (!text.control) return;
        uint32_t previous = text.surface;
        text = {};
        text_update(backend.context, previous, 0, 0, 0);
    }

    void withdraw_text_window(uint32_t id)
    {
        if (id == text.target || id == text.reply) clear_text_input();
    }

    void text_request(Window *window, const uint8_t *bytes)
    {
        uint32_t reply = word(bytes + 12), control = word(bytes + 16), enabled = word(bytes + 28);
        if (!window || !reply || !control || enabled > 1) return;
        if (text.control)
        {
            if (window->id != text.target || reply != text.reply || control != text.control) return;
            if (!enabled) return clear_text_input();
        }
        if (!enabled || !text_target(*window)) return;
        // GTK and the Chromium top level may use separate X connections.
        // Bind one fresh, hidden root child to one focus lifetime. Never let
        // a delayed enable reuse it after a focus switch or explicit disable.
        Window *receiver = find(reply);
        if (!receiver || !receiver->root_child || receiver->mapped || receiver->surface ||
            (!text.control && !receiver->text_reply_available)) return;
        receiver->text_reply_available = false;
        text = {window->id, reply, window->surface, control};
        text_update(backend.context, text.surface, control, int32_t(word(bytes + 20)), int32_t(word(bytes + 24)));
    }

    bool simple(uint8_t opcode, uint32_t id)
    {
        uint8_t bytes[8] = {opcode}; put32(bytes + 4, id); return request(bytes, sizeof(bytes));
    }
    bool property(uint32_t window, uint32_t name, uint32_t type, uint8_t format, const void *data, size_t count)
    {
        uint8_t bytes[24 + window_limit * sizeof(uint32_t)] = {18};
        size_t size = count * (format / 8);
        if (size > sizeof(bytes) - 24) return fail("XWM property too large");
        put32(bytes + 4, window); put32(bytes + 8, name); put32(bytes + 12, type);
        bytes[16] = format; put32(bytes + 20, uint32_t(count));
        if (size) memcpy(bytes + 24, data, size);
        return request(bytes, 24 + ((size + 3) & ~size_t(3)));
    }
    void set_listed(Window &window, bool listed)
    {
        client_list_dirty |= window.listed != listed;
        window.listed = listed;
    }
    bool publish_client_list()
    {
        // Wayland surface creation can lag behind X11 mapping. Publish a
        // window only when its association succeeds, in X11 mapping order.
        const Window *ordered[window_limit];
        size_t count = 0;
        for (const auto &window : windows)
        {
            if (!window.listed) continue;
            size_t position = count;
            while (position && ordered[position - 1]->map_order > window.map_order)
            {
                ordered[position] = ordered[position - 1];
                --position;
            }
            ordered[position] = &window;
            ++count;
        }
        uint32_t ids[window_limit];
        for (size_t i = 0; i < count; ++i) ids[i] = ordered[i]->id;
        client_list_dirty = false;
        return property(root, atoms[NetClientList], 33, 32, ids, count);
    }
    bool get_property(uint32_t window, unsigned atom)
    {
        Window *entry_window = find(window);
        if (entry_window)
        {
            if (atom == Protocols) entry_window->protocols_known = false;
            if (atom == Hints) entry_window->hints_known = false;
            if (atom == MotifHints) entry_window->decoration = Decoration::Pending;
            if (atom == NetWindowType) entry_window->type_known = false;
            if (atom == TransientFor) entry_window->transient_known = false;
        }
        // Coalesce repeated PropertyNotify while its bounded read is in flight.
        for (auto &entry : replies)
            if (entry.used && entry.kind == Property && entry.window == window && entry.detail == atom)
            { entry.refresh = true; return true; }
        uint8_t bytes[24] = {20};
        put32(bytes + 4, window); put32(bytes + 8, atoms[atom]);
        put32(bytes + 20, atom == MotifHints ? 3 : 256); // Only flags, functions and decorations are needed.
        return request(bytes, sizeof(bytes), Property, window, atom, true);
    }
    bool observe(Window &window)
    {
        uint8_t attributes[16] = {2};
        put32(attributes + 4, window.id); put32(attributes + 8, 1U << 11);
        put32(attributes + 12, (1U << 22) | (1U << 17));
        return request(attributes, sizeof(attributes)) && get_property(window.id, Protocols) &&
               get_property(window.id, Hints) && get_property(window.id, Name) &&
               get_property(window.id, Utf8Name) &&
               (window.initial_state_known || get_property(window.id, NetState));
    }
    bool initialize()
    {
        if (initialized || atom_count != atom_limit() || !composite_ready) return true;
        initialized = true;
        uint8_t attributes[16] = {2};
        put32(attributes + 4, root); put32(attributes + 8, 1U << 11);
        put32(attributes + 12, (1U << 19) | (1U << 20) | (1U << 22));
        if (!request(attributes, sizeof(attributes))) return false;
        uint8_t create_window[32] = {1};
        put32(create_window + 4, owner); put32(create_window + 8, root);
        put16(create_window + 16, 1); put16(create_window + 18, 1); put16(create_window + 22, 2); // InputOnly.
        if (!request(create_window, sizeof(create_window))) return false;
        uint8_t selection[16] = {22};
        put32(selection + 4, owner); put32(selection + 8, atoms[WmSelection]);
        const char title[] = "XJ380 X11";
        uint32_t supported[] = {atoms[NetWmCheck], atoms[Utf8Name], atoms[NetClose], atoms[NetClientList], atoms[NetState],
                                atoms[NetMaxH], atoms[NetMaxV], atoms[NetHidden], atoms[NetActive],
                                0, 0};
        size_t supported_count = backend.window_action ? 9 : 4;
        if (fullscreen_supported) supported[supported_count++] = atoms[NetFullscreen];
        if (backend.pointer_drag) supported[supported_count++] = atoms[NetMoveResize];
        if (!property(root, atoms[NetWmCheck], 33, 32, &owner, 1) ||
            !property(owner, atoms[NetWmCheck], 33, 32, &owner, 1) ||
            !property(owner, atoms[Utf8Name], atoms[Utf8], 8, title, sizeof(title) - 1) ||
            !property(root, atoms[NetSupported], 4, 32, supported, supported_count) ||
            !publish_client_list() ||
            !request(selection, sizeof(selection))) return false;
        uint8_t barrier[4] = {43}; // GetInputFocus confirms all setup requests were processed.
        return request(barrier, sizeof(barrier), Barrier, 0, 0, true);
    }
    bool handshake(const uint8_t *bytes, size_t size)
    {
        if (bytes[0] != 1 || size < 40 || !bytes[28]) return fail("Xwayland setup rejected");
        size_t screen = 40 + ((size_t(half(bytes + 24)) + 3) & ~size_t(3)) + size_t(bytes[29]) * 8;
        if (screen > size || size - screen < 40) return fail("invalid X11 screen");
        root = word(bytes + screen);
        uint32_t base = word(bytes + 12), mask = word(bytes + 16);
        if (!root || !mask) return fail("invalid X11 resources");
        owner = base | (mask & (0U - mask));
        setup = true;
        for (unsigned i = 0; i < atom_limit(); ++i)
        {
            uint8_t request_bytes[128] = {16};
            size_t length = strlen(names[i]); put16(request_bytes + 4, uint16_t(length));
            memcpy(request_bytes + 8, names[i], length);
            if (!request(request_bytes, 8 + ((length + 3) & ~size_t(3)), Intern, 0, i, true)) return false;
        }
        uint8_t composite[20] = {98}; put16(composite + 4, 9); memcpy(composite + 8, "Composite", 9);
        return request(composite, sizeof(composite), Composite, 0, 0, true);
    }
    bool response(const uint8_t *bytes, size_t size)
    {
        Pending *pending = nullptr;
        for (auto &entry : replies) if (entry.used && entry.sequence == half(bytes + 2)) { pending = &entry; break; }
        if (!pending) return fail("unmatched X11 reply");
        Pending value = *pending; pending->used = false;
        if (value.kind == Intern)
        {
            if (!word(bytes + 8)) return fail("X11 atom allocation failed");
            atoms[value.detail] = word(bytes + 8); ++atom_count;
            return initialize();
        }
        if (value.kind == Composite)
        {
            if (!bytes[8]) return fail("X11 Composite extension unavailable");
            uint8_t redirect[12] = {bytes[9], 2}; put32(redirect + 4, root); redirect[8] = 1;
            composite_ready = true;
            return request(redirect, sizeof(redirect)) && initialize();
        }
        if (value.kind == Barrier) { usable = true; return true; }
        Window *window = find(value.window);
        if (!window) return true; // A window can disappear before its property reply.
        if ((value.detail == MotifHints || value.detail == NetWindowType || value.detail == TransientFor) &&
            (!window->mapped || !window->map_order || window->listed || window->override_redirect))
            return true;
        // A notification may arrive after GetProperty was processed but before
        // its reply. Read again so coalescing cannot lose the newest value.
        uint32_t type = word(bytes + 8), count = word(bytes + 16);
        unsigned format = bytes[1];
        if (format != 0 && format != 8 && format != 16 && format != 32) return fail("invalid X11 property format");
        if (uint64_t(count) * (format / 8) > size - 32) return fail("invalid X11 property length");
        // Do not act on an obsolete WM_PROTOCOLS result: a newer reply can
        // enable graceful close, while killing the whole client is irreversible.
        if (value.refresh) return get_property(value.window, value.detail);
        if (value.detail == Protocols)
        {
            window->delete_window = window->take_focus = false;
            for (unsigned i = 0; format == 32 && type == 4 && i < count; ++i)
            {
                uint32_t atom = word(bytes + 32 + i * 4);
                window->delete_window |= atom == atoms[DeleteWindow];
                window->take_focus |= atom == atoms[TakeFocus];
            }
            window->protocols_known = true;
        }
        else if (value.detail == Hints)
        {
            bool input_hint = format == 32 && type == atoms[Hints] && count >= 2 && (word(bytes + 32) & 1);
            window->accepts_input = !input_hint || word(bytes + 36) != 0;
            window->hints_known = true;
        }
        else if (value.detail == MotifHints)
        {
            window->decoration = Decoration::Native;
            window->resize_border_only = false;
            if (format == 32 && type == atoms[MotifHints] && count >= 3 && (word(bytes + 32) & motif_has_decorations))
            {
                uint32_t requested = word(bytes + 40);
                // ALL reverses the interpretation of the individual bits.
                uint32_t effective = (requested & motif_decor_all) ? motif_decor_parts & ~requested : requested;
                window->resize_border_only = effective == (motif_decor_border | motif_decor_resize_handles);
                if (!effective) window->decoration = Decoration::Client;
            }
            window->dirty = true;
        }
        else if (value.detail == NetWindowType)
        {
            window->type_known = true;
            window->dialog = type == 4 && format == 32 && count && word(bytes + 32) == atoms[NetDialog];
        }
        else if (value.detail == TransientFor)
        {
            window->transient_known = true;
            window->transient_for = type == 33 && format == 32 && count == 1 ? word(bytes + 32) : 0;
        }
        else if (value.detail == NetState && window->mapped && !window->initial_state_known)
        {
            // A withdrawn client may replace its initial state repeatedly.
            // Late replies must not freeze that state or queue an action for
            // the next map; observe() reads the final property on remapping.
            window->initial_state_known = true;
            window->dirty = true;
            bool horizontal = false, vertical = false, fullscreen = false;
            for (unsigned i = 0; format == 32 && type == 4 && i < count; ++i)
            {
                horizontal |= word(bytes + 32 + i * 4) == atoms[NetMaxH];
                vertical |= word(bytes + 32 + i * 4) == atoms[NetMaxV];
                fullscreen |= word(bytes + 32 + i * 4) == atoms[NetFullscreen];
            }
            if (!window->override_redirect && horizontal && vertical && !window->action)
                window->action = Maximize;
            if (!window->override_redirect && fullscreen_supported && fullscreen)
            {
                if (!window->fullscreen_action) window->fullscreen_action = EnterFullscreenRequest;
                // A toggle can precede this asynchronous initial-state reply.
                // It must invert the requested initial fullscreen state rather
                // than an uninitialized cached native flag.
                else if (window->fullscreen_action == ToggleFullscreenRequest)
                    window->fullscreen_action = LeaveFullscreenRequest;
            }
        }
        else if (value.detail == Utf8Name && (!format || type != atoms[Utf8]))
        {
            window->utf8_name = false;
            return get_property(value.window, Name);
        }
        else if (format == 8 && ((value.detail == Utf8Name && type == atoms[Utf8]) ||
                                (value.detail == Name && type == 31 && !window->utf8_name)))
        {
            size_t length = count < sizeof(window->title) - 1 ? count : sizeof(window->title) - 1;
            memcpy(window->title, bytes + 32, length); window->title[length] = 0;
            for (size_t i = 0; i < length; ++i)
                if (uint8_t(window->title[i]) < 32) window->title[i] = ' ';
            window->utf8_name |= value.detail == Utf8Name;
            window->dirty = true;
        }
        return true;
    }
    bool move_resize(const Window &window, const uint8_t *bytes)
    {
        // EWMH orders the edges clockwise from top-left, followed by move.
        constexpr uint8_t edges[] = {5, 1, 9, 8, 10, 2, 6, 4, 0};
        uint32_t direction = word(bytes + 20), button = word(bytes + 24), source = word(bytes + 28);
        if (!backend.pointer_drag || !window.listed || window.decoration != Decoration::Client ||
            window.minimized || direction >= sizeof(edges) || button > 1 || source > 2)
            return true;
        // X coordinates and a button number alone do not authorize a drag.
        // The native backend uses its current pointer and press owner.
        return backend.pointer_drag(backend.context, window.surface, edges[direction]) ||
               fail("X11 drag input handoff failed");
    }
    bool event(const uint8_t *bytes)
    {
        unsigned kind = bytes[0] & 127;
        if (kind == 0)
        {
            // Destruction can race any window request; withdrawal can also
            // make a SetInputFocus target unviewable (BadMatch). Do not retry
            // stale focus targets or hide other BadMatch/setup/BadAccess errors.
            for (auto &entry : replies)
                if (entry.used && entry.sequence == half(bytes + 2)) entry.used = false;
            if (bytes[1] == 3) withdraw_text_window(word(bytes + 4)); // BadWindow, including a late SendEvent.
            return (initialized && (bytes[1] == 3 || bytes[1] == 9 || (bytes[1] == 8 && bytes[10] == 42))) ||
                   fail("X11 request rejected");
        }
        if (kind == 16) // CreateNotify
        {
            if (word(bytes + 4) != root || word(bytes + 8) == owner) return true;
            Window *window = find(word(bytes + 8), true);
            if (!window) return fail("X11 window limit reached");
            if (!(bytes[0] & 128) && !window->root_child)
                window->root_child = window->text_reply_available = true;
            window->x = int16_t(half(bytes + 12));
            window->y = int16_t(half(bytes + 14));
            window->override_redirect = bytes[22];
            return observe(*window);
        }
        if (kind == 17 || kind == 18) // Destroy/UnmapNotify
        {
            Window *window = find(word(bytes + 8));
            if (!window) return true;
            withdraw_text_window(window->id);
            window->text_reply_available = false;
            set_listed(*window, false);
            if (window->surface)
                backend.window(backend.context, window->surface, window->title, false, window->decorated());
            if (active == window->id)
            {
                active = 0;
                if (!property(root, atoms[NetActive], 33, 32, &active, 1)) return false;
            }
            if (kind == 17) *window = {};
            else
            {
                window->mapped = false; window->dirty = true; window->surface = 0;
                window->map_order = window->parent_map_order = 0;
                window->decoration = Decoration::Pending;
                window->action = 0; window->focus_pending = window->close_pending = false;
                window->fullscreen_action = NoFullscreenRequest; window->fullscreen = false;
                window->activate_pending = false;
                window->initial_state_known = false; window->maximized = window->minimized = false;
                window->transient_for = 0;
                window->dialog = window->resize_border_only = window->managed_popup = false;
                uint32_t withdrawn[2] = {0, 0};
                if (!property(window->id, atoms[WmState], atoms[WmState], 32, withdrawn, 2)) return false;
            }
            return true;
        }
        if (kind == 19 || kind == 20) // MapNotify/MapRequest
        {
            uint32_t id = word(bytes + 8);
            if (id == owner) return true;
            Window *window = find(id, true);
            if (!window) return fail("X11 window limit reached");
            window->text_reply_available = false;
            if (id == text.reply) clear_text_input();
            if (kind == 19)
            {
                window->override_redirect = bytes[12];
                if (window->override_redirect && id == text.target) clear_text_input();
                // Wait for a server notification on the root. MapRequest
                // can precede a failed map or a change in override-redirect.
                if (!(bytes[0] & 128) && word(bytes + 4) == root && !window->map_order)
                {
                    window->map_order = ++next_map_order;
                    if (!window->override_redirect && (!get_property(id, MotifHints) ||
                        !get_property(id, NetWindowType) || !get_property(id, TransientFor))) return false;
                }
            }
            window->mapped = true; window->dirty = true;
            return observe(*window) && (kind != 20 || simple(8, id));
        }
        if (kind == 21 && word(bytes + 12) != root) // ReparentNotify
        {
            Window *window = find(word(bytes + 8));
            if (window)
            {
                withdraw_text_window(window->id);
                window->root_child = window->text_reply_available = false;
            }
            return true;
        }
        if (kind == 22) // ConfigureNotify
        {
            Window *window = find(word(bytes + 8));
            if (window)
            {
                window->x = int16_t(half(bytes + 16));
                window->y = int16_t(half(bytes + 18));
            }
            if (window && backend.trace)
            {
                // above-sibling occupies bytes 12–15 before the signed origin.
                TraceEvent event = {ConfigureNotify, half(bytes + 2), window->id, window->surface,
                                    half(bytes + 20), half(bytes + 22), int16_t(half(bytes + 16)),
                                    int16_t(half(bytes + 18))};
                backend.trace(backend.context, event);
            }
            return true;
        }
        if (kind == 23) // ConfigureRequest
        {
            Window *window = find(word(bytes + 8));
            if (window && window->mapped && window->fullscreen && fullscreen_supported)
            {
                // A client resize cannot make the X drawable disagree with
                // the actual native fullscreen content. Native state wins.
                WindowState actual = {};
                if (!backend.window_action(backend.context, window->surface, Query, actual)) return true;
                window->maximized = actual.maximized;
                window->fullscreen = actual.fullscreen;
                return publish_state(*window) && configure(*window, actual.width, actual.height);
            }
            uint8_t configure[40] = {12}; put32(configure + 4, word(bytes + 8));
            uint16_t mask = half(bytes + 26) & 127; put16(configure + 8, mask);
            uint32_t values[] = {uint32_t(int16_t(half(bytes + 16))), uint32_t(int16_t(half(bytes + 18))),
                                half(bytes + 20), half(bytes + 22), half(bytes + 24), word(bytes + 12), bytes[1]};
            size_t offset = 12;
            for (unsigned i = 0; i < 7; ++i) if (mask & (1U << i)) { put32(configure + offset, values[i]); offset += 4; }
            return request(configure, offset);
        }
        if (kind == 28) // PropertyNotify
        {
            timestamp = word(bytes + 12);
            Window *window = find(word(bytes + 4));
            if (!window) return true;
            uint32_t property_atom = word(bytes + 8);
            const unsigned watched[] = {Protocols, Hints, Name, Utf8Name};
            for (unsigned atom : watched)
                if (property_atom == atoms[atom]) return get_property(window->id, atom);
            if (window->mapped && !window->initial_state_known && property_atom == atoms[NetState])
                return get_property(window->id, NetState);
            // Native decoration and focus policy stay fixed for one map.
            if (window->mapped && window->map_order && !window->listed && !window->override_redirect)
            {
                const unsigned initial[] = {MotifHints, NetWindowType, TransientFor};
                for (unsigned atom : initial)
                    if (property_atom == atoms[atom]) return get_property(window->id, atom);
            }
        }
        if (kind == 33 && bytes[1] == 32)
        {
            uint32_t message = word(bytes + 8);
            Window *window = find(word(bytes + 4), message == atoms[SurfaceId]);
            if (text_update && message == atoms[TextInput])
            {
                text_request(window, bytes);
                return true;
            }
            if (message == atoms[SurfaceId])
            {
                uint32_t id = word(bytes + 12);
                if (!window || !id || id >= 4096) return fail("invalid Xwayland surface association");
                Window *other = surface(id);
                if (other && other != window) return fail("duplicate Xwayland surface association");
                if (window->surface != id) withdraw_text_window(window->id);
                window->text_reply_available = false;
                window->surface = id; window->dirty = true;
            }
            else if (window && !window->override_redirect)
            {
                if (message == atoms[NetMoveResize]) return move_resize(*window, bytes);
                if (message == atoms[NetClose]) window->close_pending = true;
                else if (backend.window_action && message == atoms[NetActive] && window->mapped &&
                         word(bytes + 12) <= 2)
                {
                    // Source 0 is allowed for old clients; 1/2 mean app/pager.
                    // Activation is independent of a queued maximize request.
                    window->activate_pending = true;
                    window->activation_time = word(bytes + 16);
                }
                else if (backend.window_action && message == atoms[ChangeState] && word(bytes + 12) == 3)
                    window->action = Minimize;
                else if (backend.window_action && message == atoms[NetState])
                {
                    uint32_t operation = word(bytes + 12), first = word(bytes + 16), second = word(bytes + 20);
                    if (fullscreen_supported && window->mapped && operation <= 2 &&
                        (first == atoms[NetFullscreen] || second == atoms[NetFullscreen]))
                    {
                        // Compose requests independently of maximize/minimize
                        // and activation. Keep an unresolved toggle until Query
                        // can supply actual native state; two toggles cancel.
                        if (operation != 2)
                            window->fullscreen_action = operation ? EnterFullscreenRequest : LeaveFullscreenRequest;
                        else if (window->fullscreen_action == EnterFullscreenRequest)
                            window->fullscreen_action = LeaveFullscreenRequest;
                        else if (window->fullscreen_action == LeaveFullscreenRequest)
                            window->fullscreen_action = EnterFullscreenRequest;
                        else
                            window->fullscreen_action = window->fullscreen_action == ToggleFullscreenRequest ?
                                                        NoFullscreenRequest : ToggleFullscreenRequest;
                    }
                    // The native API currently maximizes both axes together.
                    // Do not silently turn one-axis requests into full maximize.
                    if (operation <= 2 && ((first == atoms[NetMaxH] && second == atoms[NetMaxV]) ||
                                           (first == atoms[NetMaxV] && second == atoms[NetMaxH])))
                    {
                        bool current = window->action == Maximize || (!window->action && window->maximized);
                        bool wanted = operation == 1 || (operation == 2 && !current);
                        window->action = wanted ? Maximize : Restore;
                    }
                }
            }
        }
        return true;
    }
    bool message_to(Window &window, unsigned atom, uint32_t time)
    {
        uint8_t bytes[44] = {25}; put32(bytes + 4, window.id);
        bytes[12] = 33; bytes[13] = 32; put32(bytes + 16, window.id);
        put32(bytes + 20, atoms[Protocols]); put32(bytes + 24, atoms[atom]);
        put32(bytes + 28, time);
        return request(bytes, sizeof(bytes));
    }
    bool publish_state(Window &window)
    {
        uint32_t state[2] = {window.minimized ? 3U : 1U, 0};
        if (!property(window.id, atoms[WmState], atoms[WmState], 32, state, 2)) return false;
        if (!backend.window_action) return true;
        uint32_t values[4];
        size_t count = 0;
        if (window.maximized) { values[count++] = atoms[NetMaxH]; values[count++] = atoms[NetMaxV]; }
        if (window.minimized) values[count++] = atoms[NetHidden];
        if (fullscreen_supported && window.fullscreen) values[count++] = atoms[NetFullscreen];
        return property(window.id, atoms[NetState], 4, 32, values, count);
    }
    bool configure(Window &window, uint32_t width, uint32_t height)
    {
        if (!width || !height || width > 8192 || height > 8192) return false;
        uint8_t bytes[20] = {12}; put32(bytes + 4, window.id); put16(bytes + 8, 12);
        put32(bytes + 12, width); put32(bytes + 16, height);
        if (!request(bytes, sizeof(bytes))) return false;
        if (backend.trace)
        {
            TraceEvent event = {ConfigureRequest, sequence, window.id, window.surface, width, height, 0, 0};
            backend.trace(backend.context, event);
        }
        return true;
    }
    bool apply_focus(Window &window)
    {
        if (!window.focus_pending || !window.protocols_known || !window.hints_known) return true;
        window.focus_pending = false;
        if (!window.accepts_input && !window.take_focus) return true; // ICCCM No Input model.
        if (window.accepts_input)
        {
            uint8_t bytes[12] = {42, 1}; put32(bytes + 4, window.id); put32(bytes + 8, window.focus_time);
            if (!request(bytes, sizeof(bytes))) return false;
        }
        return !window.take_focus || message_to(window, TakeFocus, window.focus_time);
    }
    bool set_focus(Window *window, uint32_t time)
    {
        for (auto &entry : windows) entry.focus_pending = false;
        if (!window || window->id != active) clear_text_input();
        active = window ? window->id : 0;
        if (!property(root, atoms[NetActive], 33, 32, &active, 1)) return false;
        if (window)
        {
            window->minimized = false;
            window->focus_pending = true;
            window->focus_time = time;
            return publish_state(*window) && apply_focus(*window);
        }
        // Native focus withdrawal must leave no X11 window focused. PointerRoot
        // would refocus a hovered client during capture cancellation, allowing
        // absolute pointer reentry to become raw motion after a cursor regrab.
        uint8_t bytes[12] = {42, 1}; put32(bytes + 4, 0); put32(bytes + 8, time);
        return request(bytes, sizeof(bytes));
    }
    bool apply_pending(Window &window)
    {
        if (window.close_pending && window.protocols_known)
        {
            window.close_pending = false;
            if (!(window.delete_window ? message_to(window, DeleteWindow, timestamp) : simple(113, window.id)))
                return false;
        }
        if (!apply_focus(window)) return false;
        if ((!window.action && !window.fullscreen_action && !window.activate_pending) ||
            !backend.window_action || !window.initial_state_known)
            return true;
        WindowState actual = {};
        if (!backend.window_action(backend.context, window.surface, Query, actual)) return true;
        bool state_action = window.action || window.fullscreen_action;
        if (window.action)
        {
            WindowAction action = WindowAction(window.action);
            window.action = 0;
            bool accepted = backend.window_action(backend.context, window.surface, action, actual);
            if (accepted && action == Minimize)
            {
                withdraw_text_window(window.id);
                window.minimized = true;
            }
        }
        if (window.fullscreen_action)
        {
            bool wanted = window.fullscreen_action == EnterFullscreenRequest ||
                          (window.fullscreen_action == ToggleFullscreenRequest && !actual.fullscreen);
            WindowAction action = wanted ? Fullscreen : Unfullscreen;
            window.fullscreen_action = NoFullscreenRequest;
            backend.window_action(backend.context, window.surface, action, actual);
        }
        if (state_action)
        {
            window.maximized = actual.maximized;
            window.fullscreen = fullscreen_supported && actual.fullscreen;
            if (!configure(window, actual.width, actual.height) || !publish_state(window)) return false;
        }
        if (window.activate_pending)
        {
            window.activate_pending = false;
            if (backend.window_action(backend.context, window.surface, Activate, actual))
            {
                window.maximized = actual.maximized;
                window.fullscreen = fullscreen_supported && actual.fullscreen;
                return set_focus(&window, window.activation_time ? window.activation_time : timestamp);
            }
        }
        return true;
    }
};

Manager *create(const Backend &backend)
{
    if (!backend.emit || !backend.window) return nullptr;
    auto *manager = static_cast<Manager *>(calloc(1, sizeof(Manager)));
    if (!manager) return nullptr;
    manager->backend = backend;
    uint8_t setup[12] = {'l', 0, 11};
    if (!backend.emit(backend.context, setup, sizeof(setup))) { free(manager); return nullptr; }
    return manager;
}
bool enable_fullscreen(Manager *manager)
{
    if (!manager || manager->failed || manager->setup || !manager->backend.window_action) return false;
    manager->fullscreen_supported = true;
    return true;
}

bool enable_text_input(Manager *manager, TextInputUpdate update)
{
    if (!manager || !update || manager->failed || manager->setup || manager->used || manager->text_update) return false;
    manager->text_update = update;
    return true;
}

bool commit_text(Manager *manager, uint32_t surface, uint32_t control, uint32_t packed_utf8)
{
    if (!manager || manager->failed) return false;
    const auto &text = manager->text;
    if (!control || text.control != control || text.surface != surface) return true;
    Window *window = manager->find(text.target);
    Window *receiver = manager->find(text.reply);
    if (!window || !manager->text_target(*window) || window->surface != surface ||
        !receiver || !receiver->root_child || receiver->mapped || receiver->surface) return true;
    const char *utf8 = reinterpret_cast<const char *>(&packed_utf8);
    size_t length = ime_utf8_scalar_bytes(utf8, sizeof(packed_utf8));
    if (!length || ime_utf8_pack(utf8, length) != packed_utf8) return true;
    // SendEvent with NoEventMask addresses only the hidden window's creator.
    uint8_t bytes[44] = {25};
    put32(bytes + 4, text.reply);
    bytes[12] = 33; bytes[13] = 32;
    put32(bytes + 16, text.reply);
    put32(bytes + 20, manager->atoms[TextInput]);
    put32(bytes + 24, text.target);
    put32(bytes + 28, control);
    put32(bytes + 32, packed_utf8);
    return manager->request(bytes, sizeof(bytes));
}

void destroy(Manager *manager)
{
    if (manager) manager->clear_text_input();
    free(manager);
}
bool synchronize(Manager *manager)
{
    if (!manager || manager->failed) return false;
    for (auto &window : manager->windows)
    {
        if (!window.id || !window.surface) continue;
        // The backend may synchronously present an already committed Wayland
        // frame. Resolve the role before creating (and possibly focusing) it.
        if (window.mapped && !window.override_redirect && !window.listed)
        {
            if (window.decoration == Decoration::Pending || !window.type_known || !window.transient_known ||
                (window.resize_border_only && (!window.hints_known || !window.protocols_known))) continue;
            // Wine exposes resizable completion lists as managed dialogs with
            // just a resize border. Cache the role for this mapping so a later
            // WM_HINTS refresh cannot race a delayed first Wayland frame.
            window.managed_popup = window.dialog && window.resize_border_only &&
                                   !window.accepts_input && window.take_focus;
        }
        if (window.dirty && manager->backend.window(manager->backend.context, window.surface, window.title,
                                                    window.mapped, window.decorated()))
        {
            // Only a dialog that displaced its actual owner can return focus.
            // Match the mapping as well as the XID, which may be reused.
            if (window.mapped && !window.listed && !window.override_redirect && window.transient_for &&
                window.transient_for == manager->active)
            {
                Window *owner = manager->find(window.transient_for);
                if (owner && owner->listed) window.parent_map_order = owner->map_order;
            }
            window.dirty = false;
            manager->set_listed(window, window.mapped && window.map_order && !window.override_redirect);
            if (window.initial_state_known && !manager->publish_state(window)) return false;
        }
        if (window.mapped && !window.dirty && !manager->apply_pending(window)) return false;
    }
    return !manager->client_list_dirty || manager->publish_client_list();
}
bool feed(Manager *manager, const void *data, size_t length)
{
    if (!manager || manager->failed) return false;
    if ((!data && length) || length > capacity - manager->used) return manager->fail("XWM input limit exceeded");
    if (length) memcpy(manager->input + manager->used, data, length);
    manager->used += length;
    size_t offset = 0;
    while (manager->used - offset >= (manager->setup ? 32U : 8U))
    {
        const uint8_t *bytes = manager->input + offset;
        size_t size = manager->setup ? 32 : 8 + size_t(half(bytes + 6)) * 4;
        if (manager->setup && (bytes[0] == 1 || (bytes[0] & 127) == 35))
        {
            uint32_t words = word(bytes + 4);
            if (words > (capacity - 32) / 4) return manager->fail("XWM reply limit exceeded");
            size += size_t(words) * 4;
        }
        if (size > capacity) return manager->fail("XWM setup limit exceeded");
        if (size > manager->used - offset) break;
        bool success = !manager->setup ? manager->handshake(bytes, size) :
                       bytes[0] == 1 ? manager->response(bytes, size) : manager->event(bytes);
        if (!success) return false;
        offset += size;
    }
    manager->used -= offset;
    memmove(manager->input, manager->input + offset, manager->used);
    return synchronize(manager);
}
bool ready(const Manager *manager) { return manager && !manager->failed && manager->usable; }
bool resize(Manager *manager, uint32_t surface, uint32_t width, uint32_t height)
{
    Window *window = manager ? manager->surface(surface) : nullptr;
    if (!window || !width || !height || width > 8192 || height > 8192) return false;
    WindowState actual = {};
    if (manager->backend.window_action &&
        manager->backend.window_action(manager->backend.context, surface, Query, actual))
    {
        window->maximized = actual.maximized;
        window->fullscreen = manager->fullscreen_supported && actual.fullscreen;
        // Native resize notifications can still be queued across a fullscreen
        // transition. Use current client bounds on fullscreen-capable backends.
        if (manager->fullscreen_supported && actual.width && actual.height &&
            actual.width <= 8192 && actual.height <= 8192)
        {
            width = actual.width;
            height = actual.height;
        }
        if (!manager->publish_state(*window)) return false;
    }
    return manager->configure(*window, width, height);
}

bool popup_offset(Manager *manager, uint32_t surface, uint32_t parent, int32_t &x, int32_t &y)
{
    if (!manager || !surface || !parent || surface == parent) return false;
    Window *window = manager->surface(surface), *owner = manager->surface(parent);
    if (!window || !window->mapped || !owner || !owner->mapped || manager->active != owner->id) return false;
    if (!window->override_redirect && !(window->managed_popup && window->transient_for == owner->id)) return false;
    x = int32_t(window->x) - owner->x;
    y = int32_t(window->y) - owner->y;
    return true;
}

bool restore_transient_parent(Manager *manager, uint32_t surface)
{
    if (!manager || !surface || !manager->backend.window_action) return false;
    Window *dialog = manager->surface(surface);
    if (!dialog || manager->active != dialog->id || !dialog->parent_map_order) return false;
    Window *owner = manager->find(dialog->transient_for);
    if (!owner || !owner->listed || owner->minimized || owner->map_order != dialog->parent_map_order) return false;
    // The native activation generates its own focus event. Do not also
    // synthesize WM_TAKE_FOCUS here or activate an unrelated background app.
    WindowState actual = {};
    return manager->backend.window_action(manager->backend.context, owner->surface, Activate, actual);
}

bool focus(Manager *manager, uint32_t surface)
{
    if (!manager) return false;
    Window *window = surface ? manager->surface(surface) : nullptr;
    if (surface && !window) return false;
    return manager->set_focus(window, manager->timestamp);
}
bool close(Manager *manager, uint32_t surface)
{
    Window *window = manager ? manager->surface(surface) : nullptr;
    if (!window) return false;
    window->close_pending = true;
    return manager->apply_pending(*window);
}
const char *error(const Manager *manager) { return manager && manager->message ? manager->message : ""; }
}
