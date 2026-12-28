// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <syscall/syscall.h>

// Linux stream/record message ABI. The caller pins the descriptor throughout.
int64_t unix_message_send_user(fd_file_handle *file, const msghdr &message, uint64_t flags);
int64_t unix_message_receive_user(fd_file_handle *file, msghdr &message, msghdr *user_message, uint64_t flags);
int64_t unix_packet_send_buffer_user(fd_file_handle *file, const void *buffer, size_t bytes, uint64_t flags);
int64_t unix_packet_receive_buffer_user(fd_file_handle *file, void *buffer, size_t bytes, uint64_t flags);
int64_t unix_stream_send_buffer_user(fd_file_handle *file, const void *buffer, size_t bytes, uint64_t flags);
int64_t unix_stream_receive_buffer_user(fd_file_handle *file, void *buffer, size_t bytes, uint64_t flags);
