// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <task/linux_pid_namespace.h>

// The caller pins the PCB/TCB while projecting immutable process identity.
// Thread observers also hold the thread queue lock: exec can replace a
// worker's identity when it takes over the process leader's Linux TID.
template <class Process>
inline LinuxPidNamespace *linux_process_scope(const Process *process)
{
    return process ? linux_pid_identity_scope(process->linux_pid_identity) : nullptr;
}

template <class Process>
inline int32_t linux_process_pid(const Process *process, const LinuxPidNamespace *observer)
{
    return process ? linux_pid_identity_project(process->linux_pid_identity, observer, process->pid) : 0;
}

template <class Process>
inline LinuxPidNamespace *linux_process_init_scope(const Process *process)
{
    auto *scope = linux_process_scope(process);
    return scope && linux_process_pid(process, scope) == 1 ? scope : nullptr;
}

template <class Thread>
inline int32_t linux_thread_tid(const Thread *thread, const LinuxPidNamespace *observer)
{
    if (!thread || !thread->parent_group) return 0;
    auto *identity = thread->linux_tid_identity ? thread->linux_tid_identity : thread->parent_group->linux_pid_identity;
    return linux_pid_identity_project(identity, observer, thread->tid);
}

// Read group/session references with the process-list lock held. Their
// identities survive the exit of the process that created the group/session.
template <class Process>
inline int32_t linux_process_group(const Process *process, const LinuxPidNamespace *observer)
{
    return linux_pid_identity_project(process->linux_group_identity, observer, process->process_group_id);
}

template <class Process>
inline int32_t linux_process_session(const Process *process, const LinuxPidNamespace *observer)
{
    return linux_pid_identity_project(process->linux_session_identity, observer, process->session_id);
}
