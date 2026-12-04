// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

// Additive native ABI. A client-decorated NORMAL window remains managed by
// the desktop; FRAME_OFF retains its legacy semantics for existing callers.
#define XAPI_WINDOW_CONTROL 7510
#define XWIN_CLIENT_DECORATED 0x20

enum XWindowOperation
{
    XWINDOW_QUERY = 0,
    XWINDOW_MOVE = 1,
    XWINDOW_RESIZE = 2,
    XWINDOW_MINIMIZE = 3,
    XWINDOW_MAXIMIZE = 4,
    XWINDOW_RESTORE = 5,
    XWINDOW_ACTIVATE = 6,
    XWINDOW_POINTER_CAPABILITIES = 7,
    XWINDOW_POINTER_LOCK = 8,
    XWINDOW_POINTER_RELEASE = 9,
    XWINDOW_POINTER_STATUS = 10,
    XWINDOW_FULLSCREEN = 11,
    XWINDOW_UNFULLSCREEN = 12,
    XWINDOW_FULLSCREEN_CAPABILITIES = 13
};

// Nonnegative results describe actual state; failure is a negative errno.
#define XWINDOW_STATE_MAXIMIZED 1
#define XWINDOW_STATE_CLIENT_DECORATED 2
#define XWINDOW_STATE_RESIZING 4
#define XWINDOW_STATE_MOVING 8
#define XWINDOW_STATE_FULLSCREEN 16

// FULLSCREEN_CAPABILITIES accepts handle zero and argument zero. An older
// module may return -EINVAL; clients must not advertise fullscreen in that case.
#define XWINDOW_FULLSCREEN_CAP_MANAGED 1
// FULLSCREEN/UNFULLSCREEN preserve CSD, prior geometry and maximization. They
// neither activate a background window nor expose a minimized window. Both
// require argument zero and return actual state, including FULLSCREEN.

// RESIZE uses the xdg-shell edge values. MOVE/RESIZE require the caller's
// window to own the current native left-button gesture as well as protocol
// serial validation in the Wayland service. Other operations require arg=0.
// ACTIVATE restores a minimized window and requests native keyboard focus,
// preserving its maximized state and restore geometry.

// POINTER_CAPABILITIES accepts handle zero and returns XPOINTER_CAP_*.
// LOCK is an explicit opt-in to token-bearing capture messages; it returns a
// positive uint32_t lease token. RELEASE requires that token; STATUS returns
// the current token or zero. Tokens never wrap. Other pointer arguments are zero.
