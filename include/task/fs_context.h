#pragma once

#include <task/pcb.h>

// Holds both anchors from one observation, including across a concurrent chdir.
// A null stored anchor denotes the system root, which does not need a vnode pin.
class FsPathSnapshot
{
public:
    FsPathSnapshot() = default;
    FsPathSnapshot(const FsPathSnapshot &) = delete;
    FsPathSnapshot &operator=(const FsPathSnapshot &) = delete;
    ~FsPathSnapshot();

    int acquire(tcb_t task);
    bool restricted() const { return root_ != nullptr; }
    vfs_node_t root() const { return root_ ? root_ : system_root_; }
    vfs_node_t cwd() const { return cwd_ ? cwd_ : system_root_; }

private:
    friend int task_fs_inherit(tcb_t child, tcb_t parent, bool shared);
    vfs_node_t system_root_ = nullptr;
    vfs_node_t root_ = nullptr;
    vfs_node_t cwd_ = nullptr;
    uint16_t umask_ = 0;
};

// The caller retains its input vnode. A successful operation takes its own pin.
int task_fs_initialize(tcb_t task, vfs_node_t cwd);
int task_fs_inherit(tcb_t child, tcb_t parent, bool shared);
void task_fs_release(tcb_t task);
int task_fs_set_cwd(tcb_t task, vfs_node_t cwd, vfs_node_t expected_root = nullptr);
int task_fs_set_root(tcb_t task, const FsPathSnapshot &searched, vfs_node_t root);
bool task_fs_is_restricted(tcb_t task);
bool task_fs_is_exclusive(tcb_t task);
bool linux_scoped_fs_syscall_allowed(uint64_t number);
// Legacy string-based VFS callers must explicitly request a system path.
char *task_fs_cwd_path(tcb_t task, bool system_only = false);

uint16_t task_fs_umask(tcb_t task, uint16_t fallback = 0);
uint16_t task_fs_exchange_umask(tcb_t task, uint16_t mask);
void task_fs_exec_abi(tcb_t task, bool linux_abi);
