# Portable Wayland service core

This original Apache-2.0 library implements a bounded subset of the published
Wayland and xdg-shell wire protocols. It is consumed by a product user-space
adapter; it is not linked into the kernel, and it adds no standalone application
or GUI dependency to OpenXJ380's build. The product graph explicitly compiles
`server.cpp` and provides native-window callbacks through `server.h`.

`feed()` retains its drain-all behavior. `feed_budgeted()` completes at most a
positive number of requests, preserving their original order and the session's
ownership of queued bytes and FDs. `Buffered` requires resuming with no new
transport input; `NeedsInput` includes partial headers/bodies and requests
waiting for a separate FD arrival. Backend callbacks finish before either
return, so the caller can handle input between calls without reentering an
active request. Destruction also releases descriptors retained across a yield.
The product adapter services one complete request per client turn, dispatches
native input between requests, and flushes affected connections before more
client work. A request containing a single expensive operation can still block
its caller until that operation returns.

The current implementation supports the core registry, `wl_shm` pools and
buffers, xdg toplevel configuration, synchronous software presentation, frame
callbacks, output information and a seat with keyboard and pointer capabilities
when the product supplies a valid keymap FD. It implements focus, key state,
modifiers, motion, button edges, scrolling and the pointer frame boundary. The
product transports the keymap using an owned SCM_RIGHTS output queue which
handles partial writes without sending the FD twice. Each connection gets a
separate size-sealed keymap backing because write seals remain unsupported.

The v1 data-device manager makes the seat usable by toolkit clients that wait
for data transfer support before creating input devices. Within one connection,
selection sources, MIME offers, server-created offer IDs, cancellation and pipe
FD transfer have explicit ownership and real data delivery. Selection delivery
follows keyboard focus. Cross-connection selection sharing and integration with
the product's native clipboard remain pending; drag requests report unsupported.

`wl_subcompositor` v1 now provides synchronized/desynchronized surface trees.
Parent commits capture child content updates, including nested dependencies,
positions and stacking. Pending requests after a child commit do not leak into
its cached update. Released SHM buffers and immutable GPU captures are never
reread through a producer mapping. Compound frames use premultiplied-alpha
composition, logical buffer scales, bounded extents and child-local hit testing.
Destroying a role removes its cached dependencies and preserves the permanent
surface role; parent destruction or numeric ID reuse cannot revive an orphan.

`wp_single_pixel_buffer_manager_v1` v1 creates immutable 1x1 buffers from
normalized, premultiplied 32-bit RGBA values. Manager and buffer lifetimes are
independent; attaching a buffer retains its contents even after its protocol ID
is destroyed or reused. `wp_viewporter` v1 adds double-buffered source cropping
and destination scaling, including fractional source coordinates and the
buffer-scale-before-viewport ordering. The resulting logical size drives
composition, input bounds and popup placement. Viewport-only commits reuse
retained SHM pixels or immutable GPU captures, never released producer memory.
Synchronized child snapshots retain their own viewport state; viewport/surface
destruction and ID reuse cannot mutate an already captured update.

`wp_presentation` v1 is available when the adapter enables the presentation
backend with a clock ID and per-submission observation callbacks. Requests
follow the next surface commit through synchronized child snapshots. One
native observation can complete several feedbacks from the same composed
frame. Superseded cached commits and dropped frames produce `discarded`.
Sessions cancel outstanding observations on disconnect. The adapter supplies
timestamps and flags from its display path. KWin 6.8.4 in the prepared XBPS
root requires this global during nested Wayland initialization.

The advertised xdg-shell v1 also implements positioners and popups: copied
placement rules, anchor/gravity/offset, flip/slide/resize constraints, initial
configure/ack, mapped-parent checks, stacking and topmost destruction. Popup
grabs validate an input serial, deliver keyboard input to the grabbing popup,
and dismiss on an outside press or native focus/pointer withdrawal. Pointer
button sequences retain their implicit surface grab across child boundaries.
Positioner constraints use the embedding window as the work area, because the
portable backend does not expose its desktop position. V3 reactive positioning
and reposition requests are not advertised or implemented.

`Frame.origin_x/origin_y` describe the visible canvas in root-surface coordinates;
`Frame.x/y` remain pixel snapshot crop offsets. A backend must preserve that
distinction when translating input, and must read a GPU capture through the
optional immutable-capture callback when composing layers. The product's native
window adapter still clips publication to its actual window size: out-of-window
popup placement/automatic canvas growth needs a native geometry/overlay path and
is not claimed as desktop acceptance by the portable tests.

Cross-application clipboard and IME remain unimplemented. Client cursor requests currently retain the native cursor;
cursor-surface composition and complete implicit pointer grabs remain work in
progress. These limitations must remain visible in desktop acceptance.
The native adapter opts in to `zxdg_decoration_manager_v1`. Negotiated
server-side decoration gives the toplevel an XJ380 title bar and window
controls. Clients that draw their own decorations retain Dock membership.
The negotiated mode takes effect on a commit after the client acknowledges
the corresponding configure. An optional backend handles move, resize,
minimize, maximize and restore. Interactive requests check
the seat, live button serial, surface identity and replay; the native backend
rechecks gesture ownership. Configure states follow actual native results,
including the end of interactive resize. Host tests exercise both decoration
geometries, pixel publication, ownership and failure rollback. Native activation
also updates the toplevel's activated state; keyboard enter/leave alone does not
notify a client how to decorate its window. Activation-only configures retain
the current native maximize/resize geometry, and unmapping clears that state.
Two-surface wire tests cover activation transfer, loss/restore and remapping.
The product keyboard adapter emits a modifier-changing key before the resulting
modifier update, as required by the core protocol. Repeated key-downs and
unmatched releases after focus loss still refresh actual modifier state without
inventing a key event. The host fixture covers the complete Ctrl+P sequence and
retains the old ordering failure separately from application input timing.
The product adapter offers an optional bounded native-input trace for diagnosing
focus and interactive grab transitions. It is disabled by default and does not
change protocol handling or establish an input fix. A four-CPU original VS Code
run recorded pointer re-entry and button release after a caption move, then
closed through its CSD button with application and guest exit status 0. A later
four-CPU run on the kernel with independent mmap-search and fork/clone FPU fixes
also moved the window, physically resized it, displayed actual client reflow,
then closed through its CSD button with application and guest exit status 0.
The product service and software graphics module were unchanged in that run;
this is one combined regression, not evidence of complete desktop acceptance.
An original VS Code workbench has displayed with one title bar, maximized and
minimized from its client buttons, restored through the native Dock, edited
and saved after restoration, and exited with status 0 through its client close
button. The product's LINUX_GUI.md records the exact diagnostic artifacts and
separate remaining acceptance gates.
Complete size constraints/grabs and fullscreen remain pending.
CSD and SSD native windows also need focus recovery when an active child closes.
The product window manager now selects the topmost visible managed window after
retirement, without restoring hidden windows or stealing focus on inactive close.
The same native probe fails on the old module and passes both decoration
combinations on four CPUs with the new module, without a pointer refocus; both
guests power off normally. This is an independent native regression, not protocol
decoration negotiation or combined original VS Code acceptance.
CSD, SSD and popup roles must be tested separately; a frameless screenshot alone
does not prove window controls work.
Pool, buffer, pending/current surface and transport FD references have separate
ownership. Client disconnect retires all of them. Each committed buffer is
released once the adapter has copied its window pixels or the unmapped/cursor
surface has no pixel consumer. Retained metadata references do not authorize a
later read after release. Cursor roles persist after unmapping, and cursor
requests check the pointer resource's latest enter serial. The native cursor is
still used; this does not implement client cursor imagery or cursor hiding.

The product's independent Linux cursor probe enters a real native window,
commits and recycles 24 cursor buffers, and observes release plus frame/delete
events without creating extra native top-level windows. The same ELF stalls
waiting for release on the pre-fix core and passes on the fixed core on four
CPUs; both guests power off normally and pass read-only filesystem checks.
This regression covers buffer lifetime, not VS Code acceptance or a diagnosis
of a host memory leak. Fatal request diagnostics retain the last complete
interface/object/opcode and a bounded scalar prefix until disconnect.
State-only commits on retained native-window buffers still need a separate
pixel-ownership audit; the cursor regression does not cover that path.

References used as protocol documentation (no upstream implementation copied):

- Wayland 1.23.0 `protocol/wayland.xml`
- wayland-protocols 1.36 `stable/xdg-shell/xdg-shell.xml` and
  `unstable/xdg-decoration/xdg-decoration-unstable-v1.xml`

The product's host test links its separate test client to the host libwayland
client library and runs this production server with ASan/UBSan. It checks two
independent toplevels, keymap FD delivery, keyboard focus changes, key and
pointer events, cursor requests and object release, as well as fragmented wire
data, ancillary FD ordering, destroyed pool/buffer lifetime, configure
acknowledgements and failure cleanup. The product adapter also has separate
transport-queue tests using actual Unix sockets and descriptor passing.

An unchanged Linux VS Code binary has displayed the actual workbench in native
product windows and received native keyboard/pointer events. Diagnostic guest
evidence includes UTF-8 editing/saving, reopening the same file from an unchanged
cold-boot disk, shell/PTY interaction, and activation/restart of an original
local extension in real extension-host processes. A subsequent 6 GiB two-window
run exhausted physical allocations; an 8 GiB diagnostic displayed both windows
and exited cleanly, with typing and extension checks still incomplete. The
product's docs/LINUX_GUI.md records exact kernels, services, graphics modules,
screenshots and limits. Ordinary-desktop, sandbox, cross-application clipboard,
IME and X11 acceptance remain incomplete; no individual screenshot is a full pass.
