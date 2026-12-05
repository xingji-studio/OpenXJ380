// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <errno.h>
#include <fs/vfs/vfs.h>

// Resolve the registered endpoint by object identity after normal open access
// checks. A successful replacement owns a distinct per-open context; dup/fork
// share that open file through the existing FD/VFS reference implementation.
#ifdef XJ380
bool gfx_render_is_endpoint(vfs_node_t node);
int  gfx_render_open_file(vfs_node_t endpoint, uint64_t flags, vfs_node_t *result);
bool gfx_render_is_file(vfs_node_t node);
int  gfx_render_ioctl(vfs_node_t node, uint32_t request, void *user_argument);
bool gfx_prime_is_file(vfs_node_t node);
int64_t gfx_prime_seek(vfs_node_t node, int64_t offset, size_t whence);
#else
// The common kernel has no dependency on the product graphics module. Other
// providers retain ordinary VFS/device behavior until they supply a renderer.
inline bool gfx_render_is_endpoint(vfs_node_t)
{
    return false;
}
inline bool gfx_render_is_file(vfs_node_t)
{
    return false;
}
inline int gfx_render_open_file(vfs_node_t, uint64_t, vfs_node_t *)
{
    return -ENODEV;
}
inline int gfx_render_ioctl(vfs_node_t, uint32_t, void *)
{
    return -ENOTTY;
}
inline bool gfx_prime_is_file(vfs_node_t) { return false; }
inline int64_t gfx_prime_seek(vfs_node_t, int64_t, size_t) { return -ESPIPE; }
#endif
