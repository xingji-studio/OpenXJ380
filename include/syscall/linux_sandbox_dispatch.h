// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

struct thread_control_block;
struct X64_REGS;

// These checks are shared by the standalone and product syscall entries.
// A rejected syscall has already written the error or prepared a signal frame.
bool linux_sandbox_blocks_syscall(thread_control_block *task, uint64_t number, X64_REGS *regs);
bool linux_syscall_in_namespace(const thread_control_block *task);
