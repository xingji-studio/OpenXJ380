// SPDX-License-Identifier: Apache-2.0
#include <task/timerfd.h>
#include <syscall/fd_lifetime.h>
#include <syscall/signal.h>
#include <task/poll.h>
#include <mm/uaccess.h>
#include <mutex.h>
#include <proto.hpp>

namespace
{
constexpr int kMonotonic = 1;
constexpr int kAbsolute = 1;
constexpr uint64_t kSecond = 1000000000ULL;
constexpr uint64_t kMaxTime = 0x7fffffffffffffffULL;
int timerfd_fsid = 0;
mutex_t registration_lock = {SPIN_INIT, MUTEX_UNLOCKED, NULL, NULL, 0, true};

struct Timer
{
    mutex_t lock;
    // A zero deadline is disarmed. Poll reads this field without the mutex.
    uint64_t deadline;
    uint64_t interval;
};

bool to_nanoseconds(const LinuxTimerFdSpec::Time &time, uint64_t &value)
{
    if (time.seconds < 0 || time.nanoseconds < 0 || uint64_t(time.nanoseconds) >= kSecond) return false;
    const uint64_t fraction = uint64_t(time.nanoseconds);
    const uint64_t seconds = uint64_t(time.seconds);
    value = seconds > (kMaxTime - fraction) / kSecond ? kMaxTime : seconds * kSecond + fraction;
    return true;
}

LinuxTimerFdSpec::Time from_nanoseconds(uint64_t ns)
{
    return {int64_t(ns / kSecond), int64_t(ns % kSecond)};
}

uint64_t next_expiry(uint64_t now, uint64_t elapsed, uint64_t interval)
{
    if (!interval) return 0;
    const uint64_t remainder = interval - elapsed % interval;
    return now >= kMaxTime - remainder ? kMaxTime : now + remainder;
}

LinuxTimerFdSpec snapshot_locked(const Timer &timer, uint64_t now)
{
    uint64_t deadline = __atomic_load_n(&timer.deadline, __ATOMIC_RELAXED);
    if (deadline && deadline <= now) deadline = next_expiry(now, now - deadline, timer.interval);
    return {from_nanoseconds(timer.interval), from_nanoseconds(deadline > now ? deadline - now : 0)};
}

uint32_t observe(const Timer &timer, uint32_t events, uint64_t &wait_until)
{
    if (!(events & (EPOLLIN | EPOLLRDNORM))) return 0;
    const uint64_t deadline = __atomic_load_n(&timer.deadline, __ATOMIC_ACQUIRE);
    if (!deadline) return 0;
    if (deadline <= bootNanoTime()) return events & (EPOLLIN | EPOLLRDNORM);
    if (deadline < wait_until) wait_until = deadline;
    return 0;
}

void timer_close(void *file)
{
    auto *timer = static_cast<Timer *>(file);
    mutex_destroy(&timer->lock);
    free(timer);
}

errno_t timer_stat(void *, vfs_node_t node)
{
    node->size = ~uint64_t(0);
    return EOK;
}

errno_t timer_poll(void *file, size_t events)
{
    uint64_t ignored = ~0ULL;
    return observe(*static_cast<Timer *>(file), uint32_t(events), ignored);
}

size_t invalid_read(void *, void *, size_t, size_t) { return size_t(-EINVAL); }
size_t invalid_write(void *, const void *, size_t, size_t) { return size_t(-EINVAL); }
errno_t invalid_mount(const char *, vfs_node_t) { return -ENODEV; }
size_t invalid_link(vfs_node_t, void *, size_t, size_t) { return size_t(-EINVAL); }
errno_t invalid_mk(void *, const char *, vfs_node_t) { return -EINVAL; }
errno_t invalid_ioctl(void *, size_t, void *) { return -ENOTTY; }
errno_t invalid_rename(void *, const char *) { return -EINVAL; }

vfs_callback timer_callbacks = {
    .mount = invalid_mount,
    .unmount = (vfs_unmount_t)empty,
    .open = (vfs_open_t)empty,
    .close = timer_close,
    .read = invalid_read,
    .write = invalid_write,
    .readlink = invalid_link,
    .mkdir = invalid_mk,
    .mkfile = invalid_mk,
    .link = invalid_mk,
    .symlink = invalid_mk,
    .stat = timer_stat,
    .ioctl = invalid_ioctl,
    .dup = (vfs_dup_t)empty,
    .poll = timer_poll,
    .map = (vfs_mapfile_t)empty,
    .resize = (vfs_resize_t)empty,
    .del = (vfs_del_t)empty,
    .rename = invalid_rename,
};
} // namespace

bool timerfd_is_node(vfs_node_t node)
{
    const int id = __atomic_load_n(&timerfd_fsid, __ATOMIC_ACQUIRE);
    return id && node && node->fsid == id;
}

int timerfd_create(int clock, int flags)
{
    if (clock != kMonotonic || (flags & ~(O_NONBLOCK | O_CLOEXEC))) return -EINVAL;
    mutex_lock(&registration_lock);
    int id = __atomic_load_n(&timerfd_fsid, __ATOMIC_RELAXED);
    const int error = id ? 0 : vfs_regist_checked("timerfd", &timer_callbacks, -1, 0, &id);
    if (!error) __atomic_store_n(&timerfd_fsid, id, __ATOMIC_RELEASE);
    mutex_unlock(&registration_lock);
    if (error) return error;

    vfs_node_t node = vfs_node_alloc(NULL, "anon_timerfd");
    auto *timer = static_cast<Timer *>(calloc(1, sizeof(Timer)));
    auto *handle = static_cast<fd_file_handle *>(calloc(1, sizeof(fd_file_handle)));
    if (!node || !timer || !handle)
    {
        if (node) { free(node->name); free(node); }
        free(timer);
        free(handle);
        return -ENOMEM;
    }
    timer->lock = {SPIN_INIT, MUTEX_UNLOCKED, NULL, NULL, 0, true};
    node->type = file_stream | file_delete;
    node->fsid = id;
    node->handle = timer;
    node->size = ~uint64_t(0);
    node->flags = handle->flags = O_RDWR | flags;
    handle->node = node;
    const int fd = fd_install_handle(get_current_task()->parent_group, handle, 0, false);
    if (fd < 0) fd_retire_handle(handle);
    return fd;
}

int timerfd_set_time(fd_file_handle *handle, int flags, const LinuxTimerFdSpec *value, LinuxTimerFdSpec *old_value)
{
    if (flags & ~kAbsolute) return -EINVAL;
    if (!handle || !timerfd_is_node(handle->node)) return -EINVAL;
    auto *pagedir = get_current_task()->parent_group->pagedir;
    LinuxTimerFdSpec request;
    if (!copy_from_user_pagedir(pagedir, &request, value, sizeof(request))) return -EFAULT;
    uint64_t first, interval;
    if (!to_nanoseconds(request.value, first) || !to_nanoseconds(request.interval, interval)) return -EINVAL;

    auto *timer = static_cast<Timer *>(handle->node->handle);
    mutex_lock(&timer->lock);
    const uint64_t now = bootNanoTime();
    const LinuxTimerFdSpec old = snapshot_locked(*timer, now);
    if (first && !(flags & kAbsolute)) first = now >= kMaxTime - first ? kMaxTime : now + first;
    timer->interval = interval;
    __atomic_store_n(&timer->deadline, first, __ATOMIC_RELEASE);
    mutex_unlock(&timer->lock);
    // Reschedule waiters that had registered using a previous expiry.
    poll_notify_readiness();
    return !old_value || copy_to_user_pagedir(pagedir, old_value, &old, sizeof(old)) ? 0 : -EFAULT;
}

int timerfd_get_time(fd_file_handle *handle, LinuxTimerFdSpec *value)
{
    if (!handle || !timerfd_is_node(handle->node)) return -EINVAL;
    auto *timer = static_cast<Timer *>(handle->node->handle);
    mutex_lock(&timer->lock);
    const LinuxTimerFdSpec current = snapshot_locked(*timer, bootNanoTime());
    mutex_unlock(&timer->lock);
    auto *pagedir = get_current_task()->parent_group->pagedir;
    return copy_to_user_pagedir(pagedir, value, &current, sizeof(current)) ? 0 : -EFAULT;
}

int64_t timerfd_read_user(fd_file_handle *handle, void *buffer, size_t size, bool nonblocking)
{
    if (size < sizeof(uint64_t)) return -EINVAL;
    auto *timer = static_cast<Timer *>(handle->node->handle);
    auto *task = get_current_task();
    while (true)
    {
        const uint32_t observed = poll_readiness_snapshot();
        mutex_lock(&timer->lock);
        const uint64_t deadline = __atomic_load_n(&timer->deadline, __ATOMIC_RELAXED);
        const uint64_t now = bootNanoTime();
        if (deadline && deadline <= now)
        {
            const uint64_t elapsed = now - deadline;
            const uint64_t count = timer->interval ? 1 + elapsed / timer->interval : 1;
            if (!copy_to_user_pagedir(task->parent_group->pagedir, buffer, &count, sizeof(count)))
            {
                mutex_unlock(&timer->lock);
                return -EFAULT;
            }
            __atomic_store_n(&timer->deadline, next_expiry(now, elapsed, timer->interval), __ATOMIC_RELEASE);
            mutex_unlock(&timer->lock);
            return sizeof(count);
        }
        mutex_unlock(&timer->lock);
        if (nonblocking) return -EAGAIN;
        if (signals_pending_quick(task)) return -EINTR;
        poll_wait_readiness(observed, deadline ? deadline : ~0ULL, true);
    }
}

uint32_t timerfd_poll_events(vfs_node_t node, uint32_t events, uint64_t &wait_until)
{
    return observe(*static_cast<Timer *>(node->handle), events, wait_until);
}
