// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <task/pcb.h>

int pidfd_create(int pid, uint32_t flags);
// The caller must retain the open file with FdOperation throughout the wait.
int pidfd_target(vfs_node_t node, uint64_t &pid);
