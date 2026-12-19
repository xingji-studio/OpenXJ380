// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <net/socket.h>
#include <syscall/syscall.h>

// Callers retain their FdOperation throughout these calls. Never resolve the
// numeric descriptor again after it may have been closed and reused.
bool    socket_netlink_file(fd_file_handle *file);
ssize_t socket_netlink_receive(fd_file_handle *file, void *buffer, size_t size, uint64_t flags, sockaddr_nl *source,
                               bool *credentials);
int64_t netlink_message_receive_user(fd_file_handle *file, msghdr &message, msghdr *user_message, uint64_t flags);
