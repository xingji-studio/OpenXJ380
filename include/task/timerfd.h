// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <syscall/syscall.h>

struct LinuxTimerFdSpec
{
    struct Time { int64_t seconds, nanoseconds; };
    Time interval, value;
};
static_assert(sizeof(LinuxTimerFdSpec) == 32, "Linux x86-64 itimerspec ABI");

int timerfd_create(int clock, int flags);
bool timerfd_is_node(vfs_node_t node);
int timerfd_set_time(fd_file_handle *handle, int flags, const LinuxTimerFdSpec *value, LinuxTimerFdSpec *old_value);
int timerfd_get_time(fd_file_handle *handle, LinuxTimerFdSpec *value);
int64_t timerfd_read_user(fd_file_handle *handle, void *buffer, size_t size, bool nonblocking);
// A pinned timer node contributes its nearest expiry to the poll wait.
uint32_t timerfd_poll_events(vfs_node_t node, uint32_t events, uint64_t &wait_until);
