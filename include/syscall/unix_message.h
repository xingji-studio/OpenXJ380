// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <syscall/syscall.h>

struct unix_sock;

// The caller pins file and endpoint throughout the operation.
int64_t unix_message_send_user(unix_sock *socket, fd_file_handle *file, const msghdr &message, uint64_t flags);
int64_t unix_message_receive_user(unix_sock *socket, fd_file_handle *file, msghdr &message,
                                  msghdr *user_message, uint64_t flags);
