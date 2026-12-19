// SPDX-License-Identifier: Apache-2.0
#include <task/pidfd.h>
#include <task/linux_task_identity.h>
#include <syscall/fd_lifetime.h>
#include <task/poll.h>
#include <mutex.h>

extern lock_queue *pcb_group_queue;

namespace {
int pidfd_fsid;
mutex_t registration_lock = {SPIN_INIT, MUTEX_UNLOCKED, NULL, NULL, 0, true};

struct ProcessDescriptor
{
    uint64_t pid;
};

// alloc_pid() monotonically assigns process identities without recycling them.
// Keep only that identity: neither poll nor a descriptor outliving waitid may
// retain a borrowed PCB. setpgid must never change process_control_block::pid.
uint32_t process_events(uint64_t pid)
{
    uint32_t events = EPOLLIN | EPOLLHUP;
    spin_lock(&pcb_group_queue->lock);
    queue_foreach(pcb_group_queue, entry)
    {
        auto *process = static_cast<pcb_t>(entry->data);
        if (!process || process->pid != pid) continue;
        TaskStatus status = __atomic_load_n(&process->status, __ATOMIC_ACQUIRE);
        if (status == ZOMBIE || (status == WAIT && __atomic_load_n(&process->wait_owner, __ATOMIC_ACQUIRE)))
            events = EPOLLIN;
        else if (status != DEATH && status != OUT)
            events = 0;
        break;
    }
    spin_unlock(&pcb_group_queue->lock);
    return events;
}

errno_t descriptor_poll(void *file, size_t events)
{
    uint32_t ready = process_events(static_cast<ProcessDescriptor *>(file)->pid);
    return ready & (events | EPOLLHUP);
}

errno_t descriptor_stat(void *, vfs_node_t node)
{
    node->size = 0;
    return EOK;
}

size_t invalid_read(void *, void *, size_t, size_t) { return size_t(-EINVAL); }
size_t invalid_write(void *, const void *, size_t, size_t) { return size_t(-EINVAL); }
errno_t invalid_mount(const char *, vfs_node_t) { return -ENODEV; }
size_t invalid_link(vfs_node_t, void *, size_t, size_t) { return size_t(-EINVAL); }
errno_t invalid_mk(void *, const char *, vfs_node_t) { return -EINVAL; }
errno_t invalid_ioctl(void *, size_t, void *) { return -ENOTTY; }
errno_t invalid_rename(void *, const char *) { return -EINVAL; }

vfs_callback descriptor_callbacks = {
    .mount = invalid_mount,
    .unmount = (vfs_unmount_t)empty,
    .open = (vfs_open_t)empty,
    .close = free,
    .read = invalid_read,
    .write = invalid_write,
    .readlink = invalid_link,
    .mkdir = invalid_mk,
    .mkfile = invalid_mk,
    .link = invalid_mk,
    .symlink = invalid_mk,
    .stat = descriptor_stat,
    .ioctl = invalid_ioctl,
    .dup = (vfs_dup_t)empty,
    .poll = descriptor_poll,
    .map = (vfs_mapfile_t)empty,
    .resize = (vfs_resize_t)empty,
    .del = (vfs_del_t)empty,
    .rename = invalid_rename,
};
} // namespace

int pidfd_target(vfs_node_t node, uint64_t &pid)
{
    int id = __atomic_load_n(&pidfd_fsid, __ATOMIC_ACQUIRE);
    if (!id || !node || node->fsid != id || !node->handle) return -EBADF;
    pid = static_cast<ProcessDescriptor *>(node->handle)->pid;
    return 0;
}

int pidfd_create(int pid, uint32_t flags)
{
    // PIDFD_NONBLOCK has the Linux O_NONBLOCK value. PIDFD_THREAD is not
    // supported: this kernel's descriptors refer to whole processes.
    if (pid <= 0 || (flags & ~uint32_t(O_NONBLOCK))) return -EINVAL;
    if (!pcb_group_queue) return -ESRCH;
    tcb_t task = get_current_task();
    pcb_t caller = task ? task->parent_group : NULL;
    if (!caller) return -ESRCH;
    auto *observer = linux_process_scope(caller);
    uint64_t target = 0;
    bool found = false;
    spin_lock(&pcb_group_queue->lock);
    queue_foreach(pcb_group_queue, entry)
    {
        auto *process = static_cast<pcb_t>(entry->data);
        if (process && linux_process_pid(process, observer) == pid &&
            process->status != DEATH && process->status != OUT)
        {
            target = process->pid;
            found = true;
            break;
        }
    }
    spin_unlock(&pcb_group_queue->lock);
    if (!found) return -ESRCH;

    mutex_lock(&registration_lock);
    int id = pidfd_fsid;
    int error = id ? 0 : vfs_regist_checked("pidfd", &descriptor_callbacks, -1, 0, &id);
    if (!error) __atomic_store_n(&pidfd_fsid, id, __ATOMIC_RELEASE);
    mutex_unlock(&registration_lock);
    if (error) return error;

    vfs_node_t node = vfs_node_alloc(NULL, "anon_pidfd");
    auto *descriptor = static_cast<ProcessDescriptor *>(calloc(1, sizeof(ProcessDescriptor)));
    auto *handle = static_cast<fd_file_handle *>(calloc(1, sizeof(fd_file_handle)));
    if (!node || !descriptor || !handle)
    {
        if (node) { free(node->name); free(node); }
        free(descriptor);
        free(handle);
        return -ENOMEM;
    }
    // Retain the immutable global identity, not a caller-relative PID or PCB.
    descriptor->pid = target;
    node->type = file_stream | file_delete;
    node->fsid = id;
    node->handle = descriptor;
    node->flags = handle->flags = O_RDWR | O_CLOEXEC | flags;
    handle->node = node;
    int fd = fd_install_handle(get_current_task()->parent_group, handle, 0, false);
    if (fd < 0) fd_retire_handle(handle);
    return fd;
}
