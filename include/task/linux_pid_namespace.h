// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

struct LinuxPidNamespace;
struct LinuxPidIdentity;

// These prepare private identities only. They neither register a task nor
// authorize namespace creation. Null scope denotes the initial namespace.
// The caller owns the global ID and holds the supplied scope live for the call.
// Both calls return one owned identity on success and clear it on error.
// An initial-namespace reservation succeeds with a null identity. Releasing
// a successful reservation never makes its local numbers available again.
int linux_pid_namespace_create(LinuxPidNamespace *parent, uint64_t global_id, LinuxPidIdentity *&leader);
int linux_pid_identity_reserve(LinuxPidNamespace *scope, uint64_t global_id, LinuxPidIdentity *&identity);

// PID 1 exit permanently closes reservations in this scope and descendants.
// Publication must recheck after reservation under the task publication gate.
// The initial namespace cannot be closed.
void linux_pid_namespace_close(LinuxPidNamespace *scope);
bool linux_pid_namespace_accepts_tasks(const LinuxPidNamespace *scope);

// A live identity pins its scope and every ancestor. Keep the owning
// reference live through uses of the borrowed scope, including projection.
bool linux_pid_identity_retain(LinuxPidIdentity *identity);
void linux_pid_identity_release(LinuxPidIdentity *identity); // Final release may free memory.
LinuxPidNamespace *linux_pid_identity_scope(const LinuxPidIdentity *identity);

// Zero denotes an invisible or invalid ID. The initial ID argument is used
// only for targets with no explicit identity (initial-namespace tasks).
int32_t linux_pid_identity_project(const LinuxPidIdentity *identity, const LinuxPidNamespace *observer,
                                   uint64_t initial_id = 0);
