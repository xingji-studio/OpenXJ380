// SPDX-License-Identifier: Apache-2.0
#include <task/fs_context.h>

#include <errno.h>
#include <dlinker.h>
#include <fs/vfs/vfs.h>
#include <krlibc.h>
#include <user/permissions.h>

struct TaskFsContext
{
    size_t references;
    // The VFS child lock protects the anchors and their vnode pins. Release
    // displaced pins only after unlocking: vfs_close can perform backend I/O.
    vfs_node_t root;
    vfs_node_t cwd;
    uint16_t umask;
};

static bool pin_anchor_locked(vfs_node_t node)
{
    if (!node) return true;
    if (node->refcount == uint32_t(-1)) return false;
    ++node->refcount;
    return true;
}

bool task_fs_is_restricted(tcb_t task)
{
    TaskFsContext *context = task ? task->fs_context : nullptr;
    return context && __atomic_load_n(&context->root, __ATOMIC_ACQUIRE);
}

bool task_fs_is_exclusive(tcb_t task)
{
    TaskFsContext *context = task->fs_context;
    return context && __atomic_load_n(&context->references, __ATOMIC_ACQUIRE) == 1;
}

static uint16_t *active_umask(tcb_t task)
{
    pcb_t process = task ? task->parent_group : nullptr;
    if (!process) return nullptr;
    if (process->linux_abi && task->fs_context) return &task->fs_context->umask;
    return &process->umask; // Native threads retain the existing process-wide mask.
}

uint16_t task_fs_umask(tcb_t task, uint16_t fallback)
{
    uint16_t *mask = active_umask(task);
    return mask ? __atomic_load_n(mask, __ATOMIC_RELAXED) : fallback;
}

uint16_t task_fs_exchange_umask(tcb_t task, uint16_t value)
{
    uint16_t *mask = active_umask(task);
    return mask ? __atomic_exchange_n(mask, uint16_t(value & 0777), __ATOMIC_RELAXED) : 0;
}

void task_fs_exec_abi(tcb_t task, bool linux_abi)
{
    // Called at exec publication after the old image's siblings stop. A
    // Linux-to-Linux exec retains the context and does not modify its mask.
    pcb_t process = task->parent_group;
    if (!task->fs_context || linux_abi == process->linux_abi) return;
    uint16_t *next = linux_abi ? &task->fs_context->umask : &process->umask;
    __atomic_store_n(next, task_fs_umask(task), __ATOMIC_RELAXED);
}

int FsPathSnapshot::acquire(tcb_t task)
{
    if (system_root_) return -EBUSY;
    vfs_child_lock();
    vfs_node_t system_root = rootdir;
    TaskFsContext *context = task ? task->fs_context : nullptr;
    vfs_node_t root = context ? context->root : nullptr;
    vfs_node_t cwd = context ? context->cwd : task ? task->cwd : nullptr;
    if (cwd == system_root) cwd = nullptr;

    int error = system_root ? 0 : -ENOENT;
    if (!error && !pin_anchor_locked(root)) error = -EOVERFLOW;
    if (!error)
    {
        root_ = root;
        if (!pin_anchor_locked(cwd)) error = -EOVERFLOW;
        else
        {
            cwd_ = cwd;
            system_root_ = system_root;
            umask_ = task_fs_umask(task);
        }
    }
    vfs_child_unlock();
    if (error && root_)
    {
        vfs_close(root_);
        root_ = nullptr;
    }
    return error;
}

FsPathSnapshot::~FsPathSnapshot()
{
    if (cwd_) vfs_close(cwd_);
    if (root_) vfs_close(root_);
}

int task_fs_initialize(tcb_t task, vfs_node_t cwd)
{
    auto *context = static_cast<TaskFsContext *>(calloc(1, sizeof(TaskFsContext)));
    if (!context) return -ENOMEM;
    context->references = 1;
    task->fs_context = context;
    int error = task_fs_set_cwd(task, cwd);
    if (error) task_fs_release(task);
    return error;
}

int task_fs_inherit(tcb_t child, tcb_t parent, bool shared)
{
    if (shared)
    {
        TaskFsContext *context = parent->fs_context;
        if (!context) return -EINVAL;
        size_t references = __atomic_load_n(&context->references, __ATOMIC_RELAXED);
        do
        {
            if (references == size_t(-1)) return -EOVERFLOW;
        } while (!__atomic_compare_exchange_n(&context->references, &references, references + 1, true,
                                               __ATOMIC_RELAXED, __ATOMIC_RELAXED));
        child->fs_context = context;
        return 0;
    }

    FsPathSnapshot snapshot;
    int error = snapshot.acquire(parent);
    if (error) return error;
    auto *context = static_cast<TaskFsContext *>(malloc(sizeof(TaskFsContext)));
    if (!context) return -ENOMEM;
    *context = {1, snapshot.root_, snapshot.cwd_, snapshot.umask_};
    snapshot.root_ = snapshot.cwd_ = nullptr;
    child->fs_context = context;
    return 0;
}

void task_fs_release(tcb_t task)
{
    TaskFsContext *context = task->fs_context;
    task->fs_context = nullptr;
    if (!context || __atomic_sub_fetch(&context->references, 1, __ATOMIC_ACQ_REL)) return;
    if (context->cwd) vfs_close(context->cwd);
    if (context->root) vfs_close(context->root);
    free(context);
}

int task_fs_set_cwd(tcb_t task, vfs_node_t cwd, vfs_node_t expected_root)
{
    TaskFsContext *context = task ? task->fs_context : nullptr;
    if (!context || !cwd) return -EINVAL;
    vfs_node_t old = nullptr;
    vfs_child_lock();
    vfs_node_t root = context->root ? context->root : rootdir;
    int error = expected_root && expected_root != root ? -EAGAIN : 0;
    if (!error && (cwd->type & (file_delete | file_unlinked))) error = -ENOENT;
    if (!error && !(cwd->type & file_dir)) error = -ENOTDIR;
    if (!error && context->root) error = vfs_check_ancestry_locked(root, cwd);
    if (!error)
    {
        vfs_node_t next = cwd == rootdir ? nullptr : cwd;
        if (next != context->cwd)
        {
            if (!pin_anchor_locked(next)) error = -EOVERFLOW;
            else
            {
                old = context->cwd;
                context->cwd = next;
            }
        }
    }
    vfs_child_unlock();
    if (old) vfs_close(old);
    return error;
}

int task_fs_set_root(tcb_t task, const FsPathSnapshot &searched, vfs_node_t root)
{
    TaskFsContext *context = task ? task->fs_context : nullptr;
    if (!context || !root || !searched.root()) return -EINVAL;

    vfs_node_t old_root = nullptr, old_cwd = nullptr;
    vfs_child_lock();
    vfs_node_t current = context->root ? context->root : rootdir;
    int error = current == searched.root() ? vfs_check_ancestry_locked(current, root) : -EAGAIN;
    if (!error && !(root->type & file_dir)) error = -ENOTDIR;
    if (!error && root != current)
    {
        // Keep cwd if it still lies inside the new root. Otherwise rebase it
        // in the same transaction; a shared context must never expose an
        // outside cwd after publishing the root.
        vfs_node_t cwd = context->cwd ? context->cwd : rootdir;
        bool rebase = vfs_check_ancestry_locked(root, cwd) != 0;
        if (!pin_anchor_locked(root)) error = -EOVERFLOW;
        else if (rebase && !pin_anchor_locked(root))
        {
            --root->refcount; // The caller still owns the lookup pin.
            error = -EOVERFLOW;
        }
        else
        {
            old_root = context->root;
            if (rebase)
            {
                old_cwd = context->cwd;
                context->cwd = root;
            }
            __atomic_store_n(&context->root, root, __ATOMIC_RELEASE);
        }
    }
    vfs_child_unlock();
    if (old_cwd) vfs_close(old_cwd);
    if (old_root) vfs_close(old_root);
    return error;
}

char *task_fs_cwd_path(tcb_t task, bool system_only)
{
    FsPathSnapshot snapshot;
    int error = snapshot.acquire(task);
    if (error)
    {
        permissions_set_file_error(-error);
        return nullptr;
    }
    if (system_only && snapshot.restricted())
    {
        permissions_set_file_error(EXDEV);
        return nullptr;
    }
    return snapshot.restricted() ? vfs_get_scoped_path(snapshot.root(), snapshot.cwd()) :
                                   vfs_get_fullpath(snapshot.cwd());
}

EXPORT_SYMBOL(task_fs_cwd_path);
