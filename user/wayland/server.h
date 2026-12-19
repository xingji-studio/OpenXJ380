// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>
#if __STDC_HOSTED__
#include <stddef.h>
#endif

// Original, bounded Wayland wire service. No libwayland/server implementation
// is linked into the kernel or the native desktop. All callbacks run on the
// caller's event-loop thread and must not reenter this session.
namespace xjwayland
{
enum Decoration { ClientSide = 1, ServerSide = 2 };
enum WindowAction { Move, Resize, Minimize, Maximize, Restore };
struct WindowState
{
    uint32_t width, height;
    bool maximized, resizing;
};

struct Frame
{
    // Session-owned, packed ARGB8888/XRGB8888 snapshot from shm or GPU. Borrowed for this callback only.
    const uint8_t *pixels;
    uint32_t width, height, stride, format, scale;
    int32_t x, y, content_width, content_height;
    const char *title;
    Decoration decoration;
    // Optional platform-owned immutable GPU snapshot; borrowed for present.
    // pixels is null when this is set. The backend opted in through capture.
    void *capture;
    // Surface-local origin of the visible canvas. Unlike x/y these are not
    // pixel-buffer offsets; a compound surface may extend left of its root.
    int32_t origin_x, origin_y;
};

struct Dmabuf
{
    uint32_t width, height, stride, offset, format, flags;
    uint64_t modifier;
};
struct DmabufBackend
{
    // Import borrows fd; the session closes it on every success/failure path.
    void *(*import)(void *, int fd, const Dmabuf &);
    // Complete producer synchronization and copy packed, top-down BGRA pixels
    // before returning. Only then may the session send wl_buffer.release.
    bool (*snapshot)(void *, void *image, uint8_t *pixels);
    void (*destroy)(void *, void *image);
    // Optional private GPU copy. Completion must make the producer reusable;
    // the returned snapshot survives import destruction and later commits.
    void *(*capture)(void *, void *image);
    void (*release_capture)(void *, void *capture);
    // Read the immutable capture, not its already released producer image.
    bool (*read_capture)(void *, void *capture, uint8_t *pixels);
};

struct Backend
{
    void *context;
    bool (*emit)(void *, const void *, size_t);
    void *(*map)(void *, int fd, size_t);
    void (*unmap)(void *, void *, size_t);
    void (*close_fd)(void *, int);
    bool (*present)(void *, uint32_t surface, const Frame &);
    void (*hide)(void *, uint32_t surface);
    void (*title)(void *, uint32_t surface, const char *);
    uint32_t (*milliseconds)(void *);
    uint32_t output_width, output_height;
    bool (*emit_fd)(void *, const void *, size_t, int fd);
    bool (*seat_ready)(void *); // Keymap is validated and native input can reach this session.
    int keymap_fd;
    uint32_t keymap_size;
    // Returning false declines a request; never report requested state as actual state.
    bool (*window_action)(void *, uint32_t surface, WindowAction, uint32_t edges, WindowState &);
    const DmabufBackend *dmabuf; // Optional implicit ARGB/ABGR/XRGB/XBGR8888 import capability.
};

struct Session;
// Bounded numeric context for the last complete request. This remains available
// after rejection so an adapter can identify a protocol failure before close.
struct RequestInfo
{
    const char *interface;
    uint32_t object, opcode, size, argument_count, arguments[4];
};
Session *create(const Backend &backend);
struct PresentationTime
{
    uint64_t nanoseconds, sequence;
    uint32_t refresh, flags;
};

struct PresentationBackend
{
    uint32_t clock_id;
    // Same publication contract as Backend.present. A nonzero ticket owns an
    // observation of THIS immutable submission, not the latest display frame.
    // A zero ticket explicitly means the submission was dropped (e.g. resize).
    bool (*present)(void *, uint32_t surface, const Frame &, uint64_t *ticket);
    // 0: pending, 1: displayed (fills time), 2: discarded, negative: failure.
    // Terminal results consume the ticket. No callbacks may reenter the session.
    int (*poll)(void *, uint64_t ticket, PresentationTime *time);
    void (*cancel)(void *, uint64_t ticket);
};
// Enable before the first registry, only with real per-submission completion.
// The current implementation advertises presentation-time v1.
bool enable_presentation(Session *session, const PresentationBackend &backend);
bool poll_presentation(Session *session);
// Enable before feeding requests when the adapter honors Frame.decoration.
bool enable_server_decorations(Session *session);
// Optional legacy wl_drm discovery. The caller
// validates that this is an accessible DRM render node with the same import
// backend. Configure before feeding any requests; ordinary sessions omit it.
// Only PRIME FDs are accepted; GEM names and DRM-master authentication are not.
bool enable_render_node(Session *session, const char *path);
// Enable linux-dmabuf v4 feedback for the same device that imports buffers.
// device is the Linux st_rdev of its DRM node. Before any requests, provide a
// callback that returns an independent, mmap-readable copy of the format table.
// The session closes that FD after emit_fd borrows it.
bool enable_dmabuf_feedback(Session *session, uint64_t device, int (*create_table)(void *, const void *, size_t));
// Opt in before the first request only when the adapter supplies independent,
// unclipped motion deltas. Absolute window coordinates are not sufficient.
// Ordinary native adapters leave this disabled until their input path is ready.
bool enable_relative_pointer(Session *session);
struct PointerLockBackend
{
    // Uses Backend.context. Grant only after native capture succeeds. Unlock
    // must be idempotent, including during disconnect, and must not reenter.
    bool (*lock)(void *, uint32_t surface);
    void (*unlock)(void *, uint32_t surface);
};
// Requires relative-pointer opt-in and both callbacks, before any input.
// Only full-surface locks can activate. Region-limited locks and confinement
// remain pending until those policies have a native implementation.
bool enable_pointer_constraints(Session *session, const PointerLockBackend &backend);
struct TextInputState
{
    // A new nonzero control identifies each committed enable, including
    // moves between two editors on the same surface. Coordinates are local
    // to the wl_surface, before cropping to window geometry.
    uint32_t control;
    int32_t x, y, width, height;
    bool enabled, password;
};
struct TextInputBackend
{
    // Uses Backend.context. Disable, focus loss and destruction withdraw
    // the old surface's context with a zero state. Treat hidden, sensitive
    // and PIN fields like passwords and bypass the native input method.
    void (*update)(void *, uint32_t surface, const TextInputState &);
};
// Advertise text-input-v3 (interface version 1) only after this opt-in,
// before feeding any requests, on a session with a keyboard-capable seat.
bool enable_text_input(Session *session, const TextInputBackend &backend);
// Send committed UTF-8 followed by done. Late input for an inactive,
// unfocused or protected editor is ignored without failing the connection.
bool commit_text(Session *session, uint32_t surface, const char *utf8);
void destroy(Session *session);

// Takes ownership of every supplied FD, including on failure. Bytes and FDs
// are separate ordered streams: recvmsg boundaries are not protocol boundaries.
bool feed(Session *session, const void *bytes, size_t length, const int *fds = nullptr, size_t count = 0);
enum class FeedResult { Failed, NeedsInput, Buffered };
// Same ordered byte/FD ownership as feed(), with a positive request quota.
// Buffered means the caller should resume with no additional transport input;
// NeedsInput also covers an incomplete request or its not-yet-received FD.
// A request completes before returning, so input dispatch between calls does
// not reenter an active protocol request or interrupt a backend callback.
FeedResult feed_budgeted(Session *session, const void *bytes, size_t length,
                         const int *fds, size_t count, unsigned request_limit);
bool resize(Session *session, uint32_t surface, uint32_t width, uint32_t height,
            bool maximized = false, bool resizing = false);
bool request_close(Session *session, uint32_t surface);
// Adapter-only XWM bridge, never exposed as a Wayland request. Call only on
// the dedicated socketpair session belonging to the supervised Xwayland.
// A missing surface returns false; association may precede wl_surface creation.
bool x11_window(Session *session, uint32_t surface, const char *title, bool mapped, bool decorated = true);
bool keyboard_focus(Session *session, uint32_t surface);
bool keyboard_key(Session *session, uint32_t surface, uint32_t key, bool pressed, uint32_t time);
bool keyboard_modifiers(Session *session, uint32_t surface, uint32_t depressed, uint32_t latched,
                        uint32_t locked, uint32_t group);
bool pointer_motion(Session *session, uint32_t surface, int32_t x, int32_t y, uint32_t time);
// Deltas are signed Wayland 24.8 fixed values; time_us is a monotonic 64-bit
// microsecond timestamp. Does not move/enter the pointer or synthesize deltas
// from absolute coordinates. Only the current pointer focus receives events.
bool pointer_relative_motion(Session *session, uint32_t surface, uint64_t time_us,
                             int32_t dx, int32_t dy, int32_t dx_unaccelerated, int32_t dy_unaccelerated);
bool pointer_button(Session *session, uint32_t surface, uint32_t button, bool pressed, uint32_t time);
bool pointer_axis(Session *session, uint32_t surface, uint32_t axis, int32_t value, uint32_t time);
const char *last_error(const Session *session);
RequestInfo last_request(const Session *session);
} // namespace xjwayland
