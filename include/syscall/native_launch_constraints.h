#pragma once

#include <user/linux_credentials.h>

inline bool native_launch_is_restricted(bool no_new_privs, bool has_seccomp, bool has_user_namespace)
{
    return no_new_privs || has_seccomp || has_user_namespace;
}

template <class Task>
inline bool native_launch_task_is_restricted(const Task *task)
{
    // The current TCB owns these references; exec may change its process ABI.
    // A fresh native launch does not propagate a Linux user namespace.
    return task && native_launch_is_restricted(__atomic_load_n(&task->linux_no_new_privs, __ATOMIC_ACQUIRE),
                                               task->linux_seccomp != nullptr,
                                               linux_credential_user_namespace(task->linux_credential) != nullptr);
}
