#pragma once
// SPDX-License-Identifier: Apache-2.0

#define MAX_PID_NAME_LEN 32

#include <task/pcb.h>
#include <fs/vfs/vfs.h>

struct ProcfsProcessContext;
class FdOperation;
struct LinuxCredential;
struct LinuxPidIdentity;
enum class LinuxIdMapFileKind;

// Snapshot values only: callers never retain child vnodes across directory
// refresh. The cookie resumes after a numeric FD/TID, independent of removals.
struct ProcfsDirectoryEntry
{
    uint64_t inode, cookie;
    uint8_t type;
    char name[24];
};
// Returns 1 with an owned, sorted snapshot for the root and fd/task directories, 0 for
// other directories, or a negative errno. The caller frees *entries.
int procfs_numeric_directory_snapshot(vfs_node_t directory, ProcfsDirectoryEntry **entries, size_t *count);

typedef struct proc_handle {
    char       name[64];
    char       content[256];
    vfs_node_t node;
    pcb_t      task;
    // Process files retain this stable context, never a borrowed PCB. `task`
    // remains a compatibility prefix and is NULL in persistent handles.
    ProcfsProcessContext *process;
    size_t tid; // Initial-namespace ID of a thread directory or status file.
    LinuxPidIdentity *thread_identity; // Owned by a numeric thread directory.
} proc_handle_t;

typedef struct procfs_self_handle {
    vfs_node_t self;
} procfs_self_handle_t;

void procfs_update_task_list();
// Adds actual live thread counts for /proc/PID/task directory metadata.
int procfs_stat_link_count(vfs_node_t node, uint64_t *links);
// Metadata-only follow of a final /proc/PID/fd/N magic link. Returns 1 with
// an independent descriptor pin, 0 for other nodes, or a negative errno.
int procfs_acquire_fd_link(vfs_node_t node, FdOperation &descriptor);
// For restricted-root callers holding the real procfs mount. No arbitrary
// procfs paths are accepted; results are bound to the calling process.
enum class ProcfsSelfDirectory { Descriptors, DescriptorInfo, Threads };
bool procfs_is_mount_root(vfs_node_t node);
// Return 1 with a node reference, 0 for a non-procfs anchor, or negative errno.
int procfs_retain_self_directory(vfs_node_t base, ProcfsSelfDirectory kind, vfs_node_t &node);
bool procfs_is_self_descriptor_directory(vfs_node_t node);
// The same return convention applies to a terminal numeric entry and its FD pin.
int procfs_acquire_self_descriptor(vfs_node_t base, const char *name, FdOperation &descriptor);
// These files report st_size == 0; the read callback determines their EOF.
bool procfs_file_has_dynamic_size(vfs_node_t node);
bool procfs_is_linux_id_map_node(vfs_node_t node, LinuxIdMapFileKind &kind);
// The caller holds the resolved vnode. Returns 1 with a retained target
// credential, 0 for other nodes, or a negative errno.
int procfs_acquire_linux_id_map_target(vfs_node_t node, LinuxIdMapFileKind &kind, LinuxCredential *&credential);
void procfs_on_new_task(pcb_t task);
void procfs_on_exit_task(pcb_t task);
// Before a quiescent terminal TCB is freed; FD tickets must be drained first.
bool procfs_operation_thread_exit(tcb_t task);
// Ordinary reaper task context, with no spin/backend locks held.
void procfs_reap_retired();
void procfs_setup();
