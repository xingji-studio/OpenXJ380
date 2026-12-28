// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <fs/vfs/vfs.h>

// The name is a bounded kernel string. Descriptors use ordinary FD retirement,
// dup and SCM_RIGHTS ownership; no new public vnode or module callback ABI.
int memfile_create(const char *name, unsigned flags, uint32_t uid, uint32_t gid);
bool memfile_is_node(vfs_node_t node);
int memfile_seals(vfs_node_t node, int command, uint64_t argument);
// Reserve actual zero-filled frames for a Linux fallocate(mode=0) range.
// The caller pins the writable descriptor and checks ordinary VFS permissions.
int memfile_allocate(vfs_node_t node, uint64_t offset, uint64_t length);

// Ordinary tmpfs names use the same frame ownership and mapping implementation.
// The caller owns its vnode and keeps the opaque backing until final close.
void *memfile_create_backing(vfs_node_t node);
const vfs_callback *memfile_backing_callbacks();
