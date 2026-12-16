// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
#if __STDC_HOSTED__
#include <stddef.h>
#endif

// An asynchronous X11 window manager for one private Xwayland -wm connection.
// Independent implementation of the published X11 wire protocol and ICCCM.
namespace xjx11
{
enum WindowAction { Query, Minimize, Maximize, Restore, Activate, Fullscreen, Unfullscreen };
enum TraceKind { ConfigureRequest, ConfigureNotify };
struct TraceEvent
{
    TraceKind kind;
    uint16_t sequence;
    uint32_t window, surface, width, height;
    int32_t x, y;
};
struct WindowState
{
    uint32_t width, height;
    bool maximized, fullscreen;
};

struct Backend
{
    void *context;
    bool (*emit)(void *, const void *, size_t);
    // May return false while the Wayland create_surface request is in flight.
    bool (*window)(void *, uint32_t surface, const char *, bool mapped, bool decorated);
    // Query returns false until the native window exists. Other failures
    // decline the action; properties must describe the returned actual state.
    // Activate restores a minimized window and focuses it without changing
    // maximization. Ordinary native focus changes still call focus().
    bool (*window_action)(void *, uint32_t surface, WindowAction, WindowState &);
    // The native backend verifies a live pointer gesture. Zero means move;
    // resize edges use xdg-shell values. False denotes a transport failure.
    bool (*pointer_drag)(void *, uint32_t surface, uint32_t edges);
    // Optional X11-only diagnostics. Called for geometry requests and server notifications.
    void (*trace)(void *, const TraceEvent &);
};
struct Manager;
Manager *create(const Backend &);
// Before feeding the X11 setup only. Opt in when Query/Fullscreen/Unfullscreen
// report actual native state and preserve the previous geometry/maximization.
// Keeping this disabled omits the capability and ignores fullscreen requests.
bool enable_fullscreen(Manager *);
// Opt in before setup. Coordinates are relative to the top level, at the
// bottom of the caret. A zero control withdraws the previous input context.
using TextInputUpdate = void (*)(void *context, uint32_t surface, uint32_t control, int32_t x, int32_t y);
bool enable_text_input(Manager *, TextInputUpdate update);
// One little-endian UTF-8 scalar. Stale contexts and invalid text are dropped
// without closing the shared Xwayland connection.
bool commit_text(Manager *, uint32_t surface, uint32_t control, uint32_t packed_utf8);
void destroy(Manager *);
bool feed(Manager *, const void *, size_t);
bool synchronize(Manager *);
bool ready(const Manager *);
bool resize(Manager *, uint32_t surface, uint32_t width, uint32_t height);
// Resolve a non-activating popup relative to the focused surface. Both
// positions are X root coordinates, independent of native window frames.
bool popup_offset(Manager *, uint32_t surface, uint32_t parent, int32_t &x, int32_t &y);
// Called only when the disappearing surface still owns the native keyboard.
bool restore_transient_parent(Manager *, uint32_t surface);
bool focus(Manager *, uint32_t surface);
bool close(Manager *, uint32_t surface);
const char *error(const Manager *);
}
