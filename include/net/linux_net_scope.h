// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

struct process_control_block;
using LinuxNetScope = uint64_t;

// The initial scope is zero. Private IDs are never reused within a boot:
// an endpoint can retain its scope after the process that created it exits.
int linux_net_scope_reserve(LinuxNetScope &scope);
LinuxNetScope linux_process_net_scope(const process_control_block *process);
LinuxNetScope linux_net_scope_current();
